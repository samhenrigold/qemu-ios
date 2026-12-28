/*
 * opengles -- the GL bridge's one front end: a drop-in /System/Library/Frameworks/OpenGLES.framework/OpenGLES
 * for every emulated iOS from 2.x to 5.x, iPad 1 and iPod touch 2G, over the one mbxshim core.
 *
 * The seam is the public API (docs/ipad1/gles-public-seam.md): every consumer of GL in every firmware read goes
 * through OpenGLES's exports and EAGL, and that layer barely moves between releases, while everything under it
 * (GLEngine, libGFXShared, the gld plugin, MBXGLEngine's interface) changes at every point release. So this file
 * replaces the framework whole and nothing below it is loaded: no GLEngine, no gld plugin, no libGFXShared.
 *
 *   gl*       one forwarder per name any firmware's OpenGLES exports (opengles.exports, the union of 2.2.1 to
 *             5.1.1), each routed to the core by its gles-names.h row: the hand thunk for the row's wire id if the
 *             core has one, else the generated forwarder. No current context: a no-op returning 0.
 *   egl*      2.x QuartzCore's compositor API: pixmap surfaces over CoreSurface
 *             buffers, window surfaces over a native window.
 *   EAGL      EAGLContext / EAGLSharegroup with every method any firmware's classes have, public and private:
 *             renderbufferStorage:fromDrawable: binds the layer's -nativeWindow (the closure's `version` word says
 *             whether it has 4.x's `properties` entry), presentRenderbuffer: presents into the layer's surface,
 *             attachImage:toCoreSurface:invertedRender: and 4.x's texImageIOSurface:... bind an IOSurface as a
 *             texture or as the renderbuffer, swapNotification: signals the framebuffer's swap as unaccelerated
 *             stock EAGL does (IOMobileFramebufferSwapSignal on the framebuffer it is given), 5.x's
 *             GetMacroContextPrivate hands back {GC, dispatch table} laid out as this firmware's
 *             __GLIFunctionDispatchRec, whose @encode is read out of the stock OpenGLES image in the mapped shared
 *             cache (5.x QuartzCore and CoreImage call GL only through it).
 *
 * Nothing is chosen by build number. What differs between firmwares is found when it is used: the closure's
 * version word, IOSurface or CoreSurface (iosurface_init), ES 2.0 where the firmware ships the SGX engine
 * (OpenGLES.framework/GLEngine.bundle), the dispatch layout where a caller asks for a macro context. FirmwareKit's
 * fit check proves each of these exists in the firmware at prepare time (FitCheck.glesFrontEnd).
 *
 * Linking: legacy (2.x dyld: no LC_DYLD_INFO_ONLY, classic relocations; newer dyld reads it too), r9 reserved
 * (2.x's thread pointer), fat armv6 + armv7, ARM code. The EAGL classes are static ObjC 2 class data bound to
 * CoreFoundation's NSObject, as on every firmware from 2.0 on. Build with build.sh.
 *
 * Nothing runs at load: QuartzCore links this framework into every UIKit process. The first context says hello.
 */
#define GLES_BATCH
#include "../it-gles/mbxshim.c"

#include <pthread.h>
#include "xfer-abi.h"

#define GLES_FN(n, f, id, argc, fl) GLES_ROW_##n,
enum {
#include "../../include/hw/arm/guest-services/gles-names.h"
};
#undef GLES_FN

extern int access(const char *, int);
extern int syscall(int, ...);
extern void *memset(void *, int, unsigned long);
extern int memcmp(const void *, const void *, unsigned long);
extern int strcmp(const char *, const char *);
extern int dlclose(void *);

/* ------------------------------------------------------------ the command buffer --- */

/*
 * Each trap is a guest exception round trip, so a call that returns nothing and hands the host no guest pointer
 * (gles_batchable, from the name table) is queued in its GC's buffer instead: [id | argc << 16, args...]. The
 * buffer goes to the host as one GLES_OP_BATCH trap when the same GC makes any other call, when it fills, and
 * when its context stops being current (another context may read what it queued). Nothing the guest can observe
 * happens between the queued calls and the flush.
 */
#define GLES_OP_BATCH   0x1009
#define BATCH_WORDS     4096

static void batch_flush(GuestGC *gc)
{
    unsigned n = gc ? gc->batch_len : 0;
    if (!n) return;
    gc->batch_len = 0;
    qc(GLES_OP_BATCH, gc, 2, A((unsigned)(unsigned long)gc->batch, n));   /* never batchable itself */
}

static int gles_batch(unsigned slot, void *gcp, unsigned argc, const unsigned *args)
{
    GuestGC *gc = gcp;
    unsigned i;
    if (!gc || !gc->host) return 0;
    if (slot >= sizeof(gles_batchable) || !gles_batchable[slot] || argc > 12) {
        if (slot != GLES_OP_BATCH) batch_flush(gc);
        return 0;
    }
    if (!gc->batch && !(gc->batch = calloc(BATCH_WORDS, sizeof(unsigned)))) return 0;
    if (gc->batch_len + 1 + argc > BATCH_WORDS) batch_flush(gc);
    gc->batch[gc->batch_len++] = slot | argc << 16;
    for (i = 0; i < argc; i++) gc->batch[gc->batch_len++] = args[i];
    return 1;
}

static void fe_destroy_gc(GuestGC *gc)
{
    unsigned *batch = gc ? gc->batch : 0;
    GLESDestroyGC(gc);          /* its DELETE_CONTEXT trap flushes the buffer first */
    free(batch);
}

/* ------------------------------------------------------------ the current context --- */

/* Per thread: the GC gl* calls go to, and whose it is (an EAGLContext or an egl context) so
 * +currentContext / eglGetCurrentContext answer with the object that was made current. */
typedef struct {
    GuestGC *gc;
    void *owner;
    int is_egl;
    void *draw, *read;
    void **native;
} fe_cur_t;
static pthread_key_t fe_key;
static pthread_once_t fe_once = PTHREAD_ONCE_INIT;
static void *fe_hand[GLES_N_HAND];
static unsigned fe_native_key;
static unsigned fe_native_gc_word;
static pthread_once_t fe_native_once = PTHREAD_ONCE_INIT;
static void fe_native_current(fe_cur_t *c, GuestGC *gc);

static void fe_cur_free(void *value)
{
    fe_cur_t *c = value;
    if (fe_native_key && pthread_getspecific(fe_native_key) == c->native)
        pthread_setspecific(fe_native_key, 0);
    free(c->native);
    free(c);
}

static void fe_key_init(void) { pthread_key_create(&fe_key, fe_cur_free); }

static fe_cur_t *fe_cur(int create)
{
    fe_cur_t *c;
    pthread_once(&fe_once, fe_key_init);
    c = pthread_getspecific(fe_key);
    if (!c && create && (c = calloc(1, sizeof *c))) pthread_setspecific(fe_key, c);
    return c;
}

static void fe_set_current(GuestGC *gc, void *owner, int is_egl, void *draw, void *read)
{
    fe_cur_t *c = fe_cur(gc != 0);
    if (!c) return;
    if (c->gc && c->gc != gc) batch_flush(c->gc);
    c->gc = gc; c->owner = owner; c->is_egl = is_egl; c->draw = draw; c->read = read;
    fe_native_current(c, gc);
}

static GuestGC *fe_gc(void)
{
    fe_cur_t *c = fe_cur(0);
    return c ? c->gc : 0;
}

/* ------------------------------------------------------------ what this firmware has --- */

/* ES 2.0 is the SGX's: the firmware ships its engine as OpenGLES.framework/GLEngine.bundle (the iPad's; the iPod
 * touch 2G's has MBXGLEngine.bundle, 2.x none), whether or not the binary inside is in the shared cache. */
static int fe_es2(void)
{
    static int have = -1;
    if (have < 0) have = access("/System/Library/Frameworks/OpenGLES.framework/GLEngine.bundle", 0) == 0;
    return have;
}

/* APPLE_sync (6.x and 7.x CoreAnimation fence every frame): the host runs each call to completion before the
 * next, so a fence is signaled the moment it exists. On a host that reports GLES_CAP_FENCE_FINISH (the A6's) a
 * fence first publishes queued drawing and rendered IOSurface pixels to CPU consumers; elsewhere nothing goes to
 * the host, as those boards were qualified with. */
#define FE_GL_ALREADY_SIGNALED 0x911A
static unsigned fe_fenceSync(void *gc, unsigned condition, unsigned flags)
{
    static unsigned next;
    static int finish = -1;
    (void)condition; (void)flags;
    if (gc && finish < 0) finish = (qc(GLES_OP_CAPABILITIES, gc, 0, A(0)) & GLES_CAP_FENCE_FINISH) != 0;
    if (gc && finish > 0) qc(GLES_ID_glFinish, gc, 0, A(0));
    return ++next ? next : ++next;                          /* 0 is no sync */
}
static unsigned fe_isSync(void *gc, unsigned sync) { (void)gc; return sync != 0; }
static void fe_deleteSync(void *gc, unsigned sync) { (void)gc; (void)sync; }
static unsigned fe_clientWaitSync(void *gc, unsigned sync, unsigned flags, unsigned lo, unsigned hi)
{
    (void)gc; (void)sync; (void)flags; (void)lo; (void)hi;
    return FE_GL_ALREADY_SIGNALED;
}
static void fe_waitSync(void *gc, unsigned sync, unsigned flags, unsigned lo, unsigned hi)
{
    (void)gc; (void)sync; (void)flags; (void)lo; (void)hi;
}
static void fe_getInteger64v(void *gc, unsigned pname, unsigned *params)   /* MAX_SERVER_WAIT_TIMEOUT: 0 */
{
    (void)gc; (void)pname;
    if (params) params[0] = params[1] = 0;
}
static void fe_getSynciv(void *gc, unsigned sync, unsigned pname, int bufsize, int *length, int *values)
{
    int v = pname == 0x9112 ? 0x9116 : pname == 0x9113 ? 0x9117 : pname == 0x9114 ? 0x9119 : 0;
    (void)gc; (void)sync;              /* OBJECT_TYPE: SYNC_FENCE, CONDITION: GPU_COMMANDS_COMPLETE, STATUS: SIGNALED */
    if (bufsize > 0 && values) values[0] = v;
    if (length) *length = bufsize > 0 ? 1 : 0;
}

static const char *fe_getString(void *gc, unsigned name);
static int fe_gpu(void *gc);
/* The GPUs' extension lists and limits, and the glGet thunks that clamp to them. */
#include "../it-gles/gles_gpus.h"

static int fe_readPixels(void *gc, unsigned x, unsigned y, unsigned width,
                          unsigned height, unsigned format, unsigned type, unsigned pixels)
{
    if (gc && ((GuestGC *)gc)->host && pixels) {
        unsigned alignment = 4;
        qc(GLES_ID_glGetIntegerv, gc, 2, A(0x0d05 /* GL_PACK_ALIGNMENT */,
            (unsigned)(unsigned long)&alignment));
        if (alignment == 1 || alignment == 2 || alignment == 4 || alignment == 8) {
            GuestGC layout = {0};
            layout.unpack_alignment = alignment;
            /* The shared sizing helper uses unpack fields. A local layout
             * supplies pack alignment without changing this context's uploads. */
            unsigned bytes = texture_bytes(&layout, width, height, format, type);
            guest_fault_write(pixels, bytes);
        }
    }
    return (int)qc(GLES_ID_glReadPixels, gc, 7,
        A(x, y, width, height, format, type, pixels));
}

/* The host reads a string argument with a debug read that cannot fault pages in: touch them first. */
static int fe_shaderSource(void *gc, unsigned sh, unsigned count, unsigned strs, unsigned lens)
{
    const char *const *s = (const char *const *)(unsigned long)strs;
    const int *l = (const int *)(unsigned long)lens;
    unsigned i;
    if (s && count < 4096) {
        guest_fault_read(strs, count * 4);
        if (l) guest_fault_read(lens, count * 4);
        for (i = 0; i < count; i++) {
            unsigned n = l && l[i] >= 0 ? (unsigned)l[i] : slen(s[i]) + 1;
            guest_fault_read((unsigned long)s[i], n);
        }
    }
    return (int)qc(GLES_ID_glShaderSource, gc, 4, A(sh, count, strs, lens));
}
static int fe_bindAttribLocation(void *gc, unsigned p, unsigned idx, unsigned name)
    { guest_fault_read(name, slen((const char *)(unsigned long)name) + 1);
      return (int)qc(GLES_ID_glBindAttribLocation, gc, 3, A(p, idx, name)); }
static int fe_getAttribLocation(void *gc, unsigned p, unsigned name)
    { guest_fault_read(name, slen((const char *)(unsigned long)name) + 1);
      return (int)qc(GLES_ID_glGetAttribLocation, gc, 2, A(p, name)); }
static int fe_getUniformLocation(void *gc, unsigned p, unsigned name)
    { guest_fault_read(name, slen((const char *)(unsigned long)name) + 1);
      return (int)qc(GLES_ID_glGetUniformLocation, gc, 2, A(p, name)); }

/* The first context: hello, the hand table, and what this front end found. */
static void fe_hello(void)
{
    static int done;
    long long hello;
    unsigned n = 0, hand = 0;
    if (done) return;
    done = 1;
    gles_hand_table(fe_hand);
    fe_hand[GLES_ID_glGetString] = (void *)fe_getString;
    fe_hand[GLES_ID_glGetIntegerv] = (void *)fe_getIntegerv;
    fe_hand[GLES_ID_glGetFloatv] = (void *)fe_getFloatv;
    fe_hand[GLES_ID_glGetBooleanv] = (void *)fe_getBooleanv;
    fe_hand[GLES_ID_glShaderSource] = (void *)fe_shaderSource;
    fe_hand[GLES_ID_glBindAttribLocation] = (void *)fe_bindAttribLocation;
    fe_hand[GLES_ID_glGetAttribLocation] = (void *)fe_getAttribLocation;
    fe_hand[GLES_ID_glGetUniformLocation] = (void *)fe_getUniformLocation;
    fe_hand[GLES_ID_glFenceSyncAPPLE] = (void *)fe_fenceSync;
    fe_hand[GLES_ID_glReadPixels] = (void *)fe_readPixels;
    fe_hand[GLES_ID_glIsSyncAPPLE] = (void *)fe_isSync;
    fe_hand[GLES_ID_glDeleteSyncAPPLE] = (void *)fe_deleteSync;
    fe_hand[GLES_ID_glClientWaitSyncAPPLE] = (void *)fe_clientWaitSync;
    fe_hand[GLES_ID_glWaitSyncAPPLE] = (void *)fe_waitSync;
    fe_hand[GLES_ID_glGetInteger64vAPPLE] = (void *)fe_getInteger64v;
    fe_hand[GLES_ID_glGetSyncivAPPLE] = (void *)fe_getSynciv;
    hello = gles_hello();
    iosurface_init();
#define GLES2X_FWD(export, row) n++; if (gles_fns[GLES_ROW_##row].id < GLES_N_HAND && fe_hand[gles_fns[GLES_ROW_##row].id]) hand++;
#include "gles2x_exports.h"
#undef GLES2X_FWD
    w("[gles] OpenGLES front end (contrib/gles-public): "); wd(n); w(" gl exports, "); wd(hand);
    w(" to hand thunks, "); wd(n - hand); w(" forwarded (name table version "); wx(GLES_NAMES_VERSION);
    w("), host protocol "); wd((unsigned)(hello & 0xff));
    w(fe_es2() ? "; ES 1.1 + 2.0 (GLEngine.bundle)" : "; ES 1.1 only (no GLEngine.bundle)");
    w(p_IOSurfaceGetID ? "; IOSurface" : p_IOSurfaceGetBaseAddress ? "; CoreSurface" : "; no surfaces");
    w("\n");
    if (hello < 0 || (hello & 0xff) != GLES_HELLO_PROTO) {
        w("[gles] the host speaks another wire protocol: GL calls may go astray\n");
        refused("hello:", "protocol", ~0u);
    }
}

/* One line the first time CoreAnimation's compositor takes a path through this file, so the log proves CA
 * composites through the host (a software CoreAnimation draws the same home screen and never comes here). */
static void fe_ca_path(const char *how)
{
    static int said;
    if (said++) return;
    w("[gles] CoreAnimation composites through the host (first "); w(how); w(")\n");
}

static int fe_bind_layer(GuestGC *gc, void *drawable, unsigned format);
static int fe_present(GuestGC *gc);
#include "../it-gles/fe_shared.c.inc"

const char *glGetString(unsigned name);
const char *glGetString(unsigned name)
{
    GuestGC *gc = fe_gc();
    return gc ? fe_getString(gc, name) : 0;
}

/* ----------------------------------------------------- the layer, surfaces, the swap --- */

/*
 * A CAEAGLLayer's -nativeWindow is a closure {version, attach, detach, begin, swap, collect[, properties]}
 * (_EAGLNativeWindowObject; `properties` from 4.2.1, when version > 1). The engine hands attach a callbacks block
 * {callback_data, create_buffer, destroy_buffer} (3.x's EAGLNativeWindowCallbacksRec), plus 4.x's fourth word, a
 * preflight(ctx, a, b, c) the stock engine answers with gliGetInteger(0x25B, {a, b, c})[0]; here a stays as it is.
 * The 3-word readers never see the fourth. Then the first begin (nextBuffer) gives the surface to render into, whose
 * size is the renderbuffer's (transposed when properties says so, bit 2). mbxshim.c's CoreAnimation-drawable notes
 * have the contract as read out of the stock engines.
 */
static unsigned fe_preflight(void *ctx, unsigned a, unsigned b, unsigned c)
{
    (void)ctx; (void)b; (void)c;
    return a;
}

/* Whether a w x h drawable fits the GPU's renderbuffers (gles_gpus.h): its driver gives a larger layer no storage. */
static int fe_drawable_fits(GuestGC *gc, unsigned w, unsigned h)
{
    float v[2] = { 65535, 0 };
    fe_limit(fe_gpu(gc), 0x84E8, v, 1);                                 /* MAX_RENDERBUFFER_SIZE */
    if (w <= v[0] && h <= v[0]) return 1;
    refused("drawable:", "gpu-size", w > h ? w : h);
    return 0;
}

/* NULL releases the layer (unbinds it: CA refuses a second bind while the layer still belongs to the first).
 * `format`: the GL color format the layer asked for (GL_RGB565_OES, GL_RGBA8_OES...), which the host's drawable
 * takes, so a 565 layer's alpha reads 1.0 as on the device, though its surface stays 32-bit. */
static int fe_bind_layer(GuestGC *gc, void *drawable, unsigned format)
{
    void **vt = drawable;
    ca_view_t *v = ca_view_for_gc(gc, drawable != 0);
    unsigned flags = 0, wd_, ht;
    /* The layer this view held, and its buffers' size: a rebind of the same layer may have to start from them. */
    void *was = v ? v->drawable : 0;
    unsigned was_w = v ? v->width : 0, was_h = v ? v->height : 0;
    if (v) ca_detach_view(v);
    if (!drawable) return 1;
    if (!v) {
        refused("view:", "no-slot", ~0u);
        return 0;
    }
    iosurface_init();
    v->gc = gc;
    v->block[0] = v->block;             /* create_buffer's arg0: finds this view */
    v->block[1] = (void *)ca_create_buffer;
    v->block[2] = (void *)ca_destroy_buffer;
    v->block[3] = (void *)fe_preflight;
    v->block[4] = v->block[6] = v->block[7] = 0;
    v->block[5] = gc;
    /* Always a 32-bit surface: the host renders 32-bit, and a 565 layer never reached 3.1.3's panel (GLESBindView). */
    if (!((ca_bind_fn)vt[1])(drawable, CA_FOURCC_BGRA, v->block)) {
        ca_view_t empty = {0};
        *v = empty;
        refused("ca:", "bind", ~0u);
        return 0;
    }
    v->drawable = drawable;
    if (*(int *)drawable > 1 && vt[6]) flags = ((unsigned (*)(void *))vt[6])(drawable) & ~8u;
    v->need_buffer = 1;
    /* A layer bound again keeps the buffers it has, and while the render server still holds both of them (the one
     * on screen, and the one the detach just presented) nextBuffer has none to give. They come free when this
     * transaction commits, which waits for the bind to return: waiting here only blocks in CA (about 1 s a try)
     * until the launch watchdog fires. So a rebind of the same layer takes the size its buffers have and asks for
     * one at the next frame (fe_present). Contre Jour 1.01 binds its layer again on its second turn (4.2.1), and the
     * failed bind left every frame after it nowhere: black for good. */
    if (!ca_next_buffer(v)) {
        if (drawable != was || !was_w || !was_h) {
            ca_detach_view(v);
            refused("ca:", "first-buffer", ~0u);
            return 0;
        }
        v->width = was_w;
        v->height = was_h;
    }
    wd_ = v->width; ht = v->height;
    if (flags & 4) { unsigned t = wd_; wd_ = ht; ht = t; }
    if (!fe_drawable_fits(gc, wd_, ht) || qc(GLES_OP_DRAWABLE_STORAGE, gc, 3, A(wd_, ht, format)) < 0) {
        ca_detach_view(v);
        return 0;
    }
    return 1;
}

/* The frame goes into this GC's layer surface (or, for the CA compositor, the surface it attached as the
 * renderbuffer). A buffer CA has just allocated may have no page mapped: take the frame's buffer now and touch every
 * page of it. */
static int fe_present(GuestGC *gc)
{
    ca_view_t *v = ca_view_for_gc(gc, 0);
    /* A rebound layer whose buffers are still out (fe_bind_layer) drops this frame rather than blit it to the panel. */
    if (v && v->drawable && !v->ref && !ca_next_buffer(v)) return 1;
    if (v && ca_next_buffer(v) && v->base) {
        volatile unsigned char *p = (volatile unsigned char *)(unsigned long)v->base;
        unsigned i, n = v->stride * v->height;
        for (i = 0; i < n; i += 4096) p[i] = p[i];
        if (n) p[n - 1] = p[n - 1];
    }
    return GLESPresentView(gc, 0) != 0;
}

static void *(*p_CFRetain)(const void *);
static void (*p_CFRelease)(const void *);

static void fe_cf(void)
{
    void *cf;
    if (p_CFRelease) return;
    cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", RTLD_NOW);
    if (cf) { p_CFRetain = dlsym(cf, "CFRetain"); p_CFRelease = dlsym(cf, "CFRelease"); }
}

/* The surface each view holds as its renderbuffer (attachImage: with GL_RENDERBUFFER): retained, as the stock
 * engine holds the surface it looks up by ID, so a caller's release cannot leave the view presenting into it. */
static void *fe_owned[CA_MAX_VIEWS];

static void fe_own(ca_view_t *v, void *surf)
{
    void **slot = &fe_owned[v - ca_views];
    fe_cf();
    if (surf && p_CFRetain) p_CFRetain(surf);
    if (*slot && p_CFRelease) p_CFRelease(*slot);
    *slot = surf;
}

/* An IOSurface as the color renderbuffer: this GC's view surface, the host drawable sized to it. */
static int fe_attach_renderbuffer(GuestGC *gc, void *surf)
{
    ca_view_t *v = ca_view_for_gc(gc, 1);
    if (!surf) {
        if (v) { fe_own(v, 0); v->ref = 0; v->base = 0; }
        return 1;
    }
    if (!v || !surface_capture(v, surf)) return 0;
    fe_own(v, surf);
    v->need_buffer = 0;
    return fe_drawable_fits(gc, v->width, v->height) &&
           qc(GLES_OP_DRAWABLE_STORAGE, gc, 3,
              A(v->width, v->height, v->format == 0x4c353635 ? 0x8D62 : 0x8058)) >= 0;   /* 'L565': RGB565 */
}

/* 5.x makes some layer IOSurfaces with no pixel format (IOSurfaceGetPixelFormat 0: the home screen's icon labels)
 * and describes them only by the GL format and type it binds them with; the host takes a fourcc. */
static unsigned fe_gl_fourcc(unsigned fmt, unsigned type)
{
    int ub = type == 0x1401;                          /* GL_UNSIGNED_BYTE */
    if (fmt == 0x80E1 && (ub || type == 0x8367)) return 0x42475241;   /* GL_BGRA: 'BGRA' */
    if (fmt == 0x1908 && (ub || type == 0x8367)) return 0x52474241;   /* GL_RGBA, byte or 8_8_8_8_REV: 'RGBA' */
    if (fmt == 0x1906 && ub) return 0x41303038;                       /* GL_ALPHA: 'A008' */
    if (fmt == 0x1909 && ub) return 0x4c303038;                       /* GL_LUMINANCE: 'L008' */
    if (fmt == 0x190A && ub) return 0x32433038;                       /* GL_LUMINANCE_ALPHA: '2C08' */
    if (fmt == 0x1907 && type == 0x8363) return 0x4c353635;           /* GL_RGB 5_6_5: 'L565' */
    return 0;
}

/* The framebuffer's swap, signaled once this GC's frame is in its surface: what stock EAGL does for a context the
 * GPU does not complete swaps for (8C148 -[EAGLContext swapNotification:...] 0x3555737c,
 * IOMobileFramebufferSwapSignal on the framebuffer it is given). */
static void *(*p_fbGetMain)(void **);
static int (*p_fbGetID)(void *, unsigned *);
static int (*p_fbSignal)(void *, unsigned, unsigned);

static int fe_iomfb(void)
{
    static void *h;
    if (!h && (h = dlopen("/System/Library/PrivateFrameworks/IOMobileFramebuffer.framework/IOMobileFramebuffer", RTLD_NOW))) {
        p_fbGetMain = dlsym(h, "IOMobileFramebufferGetMainDisplay");
        p_fbGetID = dlsym(h, "IOMobileFramebufferGetID");
        p_fbSignal = dlsym(h, "IOMobileFramebufferSwapSignal");
    }
    return p_fbSignal != 0;
}

static int fe_swap_signal(GuestGC *gc, void *fb, unsigned txn, unsigned layer)
{
    qc(GLES_ID_glFinish, gc, 0, A(0));          /* the frame is in the surface first */
    if (!fb || !fe_iomfb()) {
        refused("eagl:", "swap-signal", ~0u);
        return 0;
    }
    return p_fbSignal(fb, txn, layer) == 0;
}

/* ------------------------------------------- the scaler's GPU-conditioned transfers --- */

/*
 * 4.x CoreAnimation scales a layer through the M2 scaler (IOSurfaceAccelerator) after drawing its source with GL: on
 * the iPod 4's 2x panel, every 1x app's CAEAGLLayer (8C148 QuartzCore). With an ES2 render server
 * (EAGLServer::supports_iosurface_accelerator_tokens) it queues IOSurfaceAcceleratorConditionalTransferSurfaceWithSwap,
 * which returns a token and leaves the transfer waiting in AppleM2ScalerCSCDriver's copy_surface for a condition, then
 * hands the token to GL: CAEAGLContextScalarNotification -> [ctx sendNotification:IOSurfaceAcceleratorGetID(accel)
 * forTransaction:token onLayer:0]. The stock engine forwards that to the SGX, whose kernel driver releases the transfer
 * once the frame is drawn. No SGX runs here and no user client releases a condition (the scaler's has none), so the
 * transfer never ran and the layer stayed black. The GL here is done when the notification arrives, so the front end
 * takes the condition's place: the conditional call is recorded instead of queued, and the notification issues it as
 * the unconditional IOSurfaceAcceleratorTransferSurfaceWithSwap, which takes the same ten arguments (the conditional one
 * adds only the token out); likewise the plain ConditionalTransferSurface (seven) that 5.x also imports. Bound by name in each image that imports it (its lazy/non-lazy symbol pointers), so nothing
 * is per build; processes that do not import it are untouched.
 * 7.x's QuartzCore records the conditional transfers but never sends the notification to this context (11D257: every
 * token dropped, the 1x app's CAEAGLLayer black). The host finishes every call before the next, so the condition
 * only has to mean "the frame is drawn": once tokens drop with no release ever seen, each recorded transfer finishes
 * the recording thread's GL and is released at once.
 */
static unsigned fe_u32(const unsigned char *p);
#define FE_XFERS 8
typedef int (*fe_xfer_fn)(void *, void *, void *, void *, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned);
static struct fe_xfer { void *acc, *src, *dst, *props; unsigned arg[6], token, swap; } fe_xfers[FE_XFERS];
static unsigned fe_xfer_next;
static int fe_xfer_notified, fe_xfer_direct;     /* a notification ever released one; none comes: release at once */
static void fe_xfer_kick(void);
static fe_xfer_fn p_xfer, p_xferSwap;
static int (*p_accGetID)(void *, unsigned *);
static pthread_mutex_t fe_xfer_lock = PTHREAD_MUTEX_INITIALIZER;

static int fe_record_xfer(void *acc, void *src, void *dst, void *props, const unsigned *arg, unsigned swap,
                          unsigned *token)
{
    struct fe_xfer *x, old;
    unsigned i;
    fe_cf();
    if (!p_CFRetain || !src || !dst) return 0xE00002BC;            /* kIOReturnError */
    if (fe_xfer_direct && fe_gc()) qc(GLES_ID_glFinish, fe_gc(), 0, A(0));   /* the source is drawn, in guest memory */
    pthread_mutex_lock(&fe_xfer_lock);
    if (!++fe_xfer_next) fe_xfer_next = 1;                          /* 0 is no token */
    x = &fe_xfers[fe_xfer_next % FE_XFERS];
    old = *x;
    x->acc = acc; x->src = p_CFRetain(src); x->dst = p_CFRetain(dst); x->props = props ? p_CFRetain(props) : 0;
    for (i = 0; i < 6; i++) x->arg[i] = i < (swap ? 6u : 3u) ? arg[i] : 0;
    x->swap = swap;
    x->token = fe_xfer_next;
    if (token) *token = fe_xfer_next;
    if (fe_xfer_direct) {
        x->swap |= 2;
        fe_xfer_kick();
    }
    pthread_mutex_unlock(&fe_xfer_lock);
    if (old.token) {                     /* never notified: dropped, as a transfer whose condition never comes */
        if (!fe_xfer_notified && !fe_xfer_direct) {
            fe_xfer_direct = 1;
            w("[gles] scaler: no condition release arrives; conditional transfers run when recorded\n");
        }
        refused("scaler:", "token-dropped", ~0u);
        p_CFRelease(old.src); p_CFRelease(old.dst); if (old.props) p_CFRelease(old.props);
    }
    return 0;
}

/* IOSurfaceAcceleratorConditionalTransferSurfaceWithSwap: TransferSurfaceWithSwap's ten arguments, then the token. */
static int fe_cond_xfer_swap(void *acc, void *src, void *dst, void *props, unsigned a5, unsigned a6, unsigned a7,
                             unsigned a8, unsigned a9, unsigned a10, unsigned *token)
{
    unsigned arg[6] = { a5, a6, a7, a8, a9, a10 };
    return fe_record_xfer(acc, src, dst, props, arg, 1, token);
}

/* IOSurfaceAcceleratorConditionalTransferSurface (5.x imports it too): TransferSurface's seven, then the token. */
static int fe_cond_xfer(void *acc, void *src, void *dst, void *props, unsigned a5, unsigned a6, unsigned a7,
                        unsigned *token)
{
    unsigned arg[3] = { a5, a6, a7 };
    return fe_record_xfer(acc, src, dst, props, arg, 0, token);
}

/* Issues released transfers in token order, off the notifying thread: the stock condition is released in the kernel
 * while the render server goes on to end its swap, and 5.x's TransferSurfaceWithSwap waits for that swap, so issued
 * from the notification itself it never returned (9A334: SpringBoard hung at the app's first GL frame). */
static pthread_cond_t fe_xfer_ready = PTHREAD_COND_INITIALIZER;

static void *fe_xfer_worker(void *unused)
{
    (void)unused;
    for (;;) {
        struct fe_xfer x = {0};
        unsigned i;
        pthread_mutex_lock(&fe_xfer_lock);
        for (;;) {
            for (i = 0; i < FE_XFERS; i++)
                if (fe_xfers[i].token && fe_xfers[i].swap & 2 && (!x.token || fe_xfers[i].token < x.token))
                    x = fe_xfers[i];
            if (x.token) break;
            pthread_cond_wait(&fe_xfer_ready, &fe_xfer_lock);
        }
        fe_xfers[x.token % FE_XFERS].token = 0;
        pthread_mutex_unlock(&fe_xfer_lock);
        if ((x.swap & 1 ? p_xferSwap : p_xfer)(x.acc, x.src, x.dst, x.props, x.arg[0], x.arg[1], x.arg[2], x.arg[3],
                                               x.arg[4], x.arg[5]) != 0)    /* the plain call reads only its seven */
            refused("scaler:", "transfer", ~0u);
        p_CFRelease(x.src); p_CFRelease(x.dst); if (x.props) p_CFRelease(x.props);
    }
    return 0;
}

/* Releases the recorded transfer the notification (accelerator ID, token) names; 0 if it names none. */
/* Wakes the worker for a released transfer (fe_xfer_lock held). */
static void fe_xfer_kick(void)
{
    static pthread_t worker;
    if (!worker && pthread_create(&worker, 0, fe_xfer_worker, 0)) worker = 0;
    pthread_cond_signal(&fe_xfer_ready);
}

static int fe_release_xfer(unsigned id, unsigned token)
{
    unsigned i, acc_id, found = 0;
    pthread_mutex_lock(&fe_xfer_lock);
    for (i = 0; i < FE_XFERS && token && p_accGetID; i++)
        if (fe_xfers[i].token == token && p_accGetID(fe_xfers[i].acc, &acc_id) == 0 && acc_id == id) {
            fe_xfers[i].swap |= 2;      /* released */
            found = fe_xfer_notified = 1;
            fe_xfer_kick();
            break;
        }
    pthread_mutex_unlock(&fe_xfer_lock);
    return found;
}

/* Point every loaded image's symbol pointers for the two conditional calls at their recorders (32-bit Mach-O, shared
 * cache or not). */
unsigned _dyld_image_count(void);
const void *_dyld_get_image_header(unsigned);
long _dyld_get_image_vmaddr_slide(unsigned);

__attribute__((constructor)) static void fe_bind_xfer(void)
{
    unsigned n = _dyld_image_count(), i;
    p_xferSwap = (fe_xfer_fn)dlsym(RTLD_DEFAULT, "IOSurfaceAcceleratorTransferSurfaceWithSwap");
    p_xfer = (fe_xfer_fn)dlsym(RTLD_DEFAULT, "IOSurfaceAcceleratorTransferSurface");
    p_accGetID = dlsym(RTLD_DEFAULT, "IOSurfaceAcceleratorGetID");
    if (!p_xferSwap || !p_xfer || !p_accGetID) return;
    /* IOSurface can export lazy compatibility forwarders with these same
     * names. Inspect the implementation image, not RTLD_DEFAULT's forwarder. */
    void *implementation = dlopen("/System/Library/PrivateFrameworks/IOSurfaceAccelerator.framework/IOSurfaceAccelerator", RTLD_NOW);
    void *plain = implementation ? dlsym(implementation, "IOSurfaceAcceleratorTransferSurface") : 0;
    void *swap = implementation ? dlsym(implementation, "IOSurfaceAcceleratorTransferSurfaceWithSwap") : 0;
    void *conditional = implementation ? dlsym(implementation, "IOSurfaceAcceleratorConditionalTransferSurfaceWithSwap") : 0;
    int synchronous = ((uintptr_t)plain & (uintptr_t)swap & (uintptr_t)conditional & 1) &&
        fe_xfer_synchronous_alias((const unsigned char *)((uintptr_t)plain & ~(uintptr_t)1),
            (const unsigned char *)((uintptr_t)conditional & ~(uintptr_t)1),
            (const unsigned char *)((uintptr_t)swap & ~(uintptr_t)1));
    if (implementation) dlclose(implementation);
    if (synchronous) {
        /* Its native alias already performs the copy. Treating it as the old
         * eleven-argument API corrupts its caller and defers to a no-op. */
        w("[gles] IOSurfaceAccelerator synchronous transfer alias retained\n");
        return;
    }
    for (i = 0; i < n; i++) {
        const unsigned char *h = _dyld_get_image_header(i), *lc;
        unsigned long slide = (unsigned long)_dyld_get_image_vmaddr_slide(i), le = 0, k, c;
        const unsigned *symtab = 0, *dysym = 0;
        if (!h || fe_u32(h) != 0xFEEDFACE) continue;
        for (lc = h + 28, k = 0; k < fe_u32(h + 16); k++, lc += fe_u32(lc + 4)) {
            if (fe_u32(lc) == 1 && !memcmp(lc + 8, "__LINKEDIT", 11))       /* vmaddr - fileoff */
                le = fe_u32(lc + 24) + slide - fe_u32(lc + 32);
            else if (fe_u32(lc) == 2) symtab = (const unsigned *)lc;
            else if (fe_u32(lc) == 11) dysym = (const unsigned *)lc;
        }
        if (!le || !symtab || !dysym) continue;
        const unsigned char *syms = (const unsigned char *)(le + symtab[2]), *strs = (const unsigned char *)(le + symtab[4]);
        const unsigned *ind = (const unsigned *)(le + dysym[14]);
        for (lc = h + 28, k = 0; k < fe_u32(h + 16); k++, lc += fe_u32(lc + 4)) {
            if (fe_u32(lc) != 1) continue;
            for (c = 0; c < fe_u32(lc + 48); c++) {
                const unsigned char *sec = lc + 56 + 68 * c;
                unsigned type = fe_u32(sec + 56) & 0xff, j;
                void **ptrs = (void **)(fe_u32(sec + 32) + slide);
                if (type != 6 && type != 7) continue;                   /* S_NON_LAZY / S_LAZY_SYMBOL_POINTERS */
                for (j = 0; j < fe_u32(sec + 36) / 4; j++) {
                    unsigned si = ind[fe_u32(sec + 60) + j];      /* reserved1: its first indirect entry */
                    if (si & 0xC0000000u) continue;                     /* INDIRECT_SYMBOL_LOCAL / ABS */
                    const char *name = (const char *)strs + fe_u32(syms + 12 * si);
                    if (!strcmp(name, "_IOSurfaceAcceleratorConditionalTransferSurfaceWithSwap"))
                        ptrs[j] = (void *)fe_cond_xfer_swap;
                    else if (!strcmp(name, "_IOSurfaceAcceleratorConditionalTransferSurface"))
                        ptrs[j] = (void *)fe_cond_xfer;
                }
            }
        }
    }
}

/* ------------------------------------------------------ the 5.x macro context --- */

/* The stock OpenGLES image as the shared cache maps it into every process (the file this one replaces is not
 * loaded, but its bytes are there): the {__GLIFunctionDispatchRec=...} @encode naming the dispatch fields in order
 * is a C string in its __TEXT (__cstring on 3.x, __objc_methtype on 4.x/5.x), and only OpenGLES carries it. The
 * cache is found by shared_region_check_np (syscall 294), its images by its own header (dyld_v1). */
static unsigned fe_u32(const unsigned char *p) { return p[0] | p[1] << 8 | p[2] << 16 | (unsigned)p[3] << 24; }

static const unsigned *fe_stock_mh;      /* the stock OpenGLES's header in the cache, once fe_stock_encode found it */
static unsigned fe_stock_slide;

/* The stock OpenGLES's own export `_name` (name without the underscore), from its symbol table in the cache's
 * shared __LINKEDIT (symoff/stroff are cache file offsets): Thumb code gets its low bit. 6.x and 7.x carry the
 * dispatch @encode without field names, so their trampolines name the slots (gles_layout_from_exports). */
static void *fe_stock_symbol(const char *name)
{
    const unsigned char *lc;
    unsigned k, ncmds, symoff = 0, nsyms = 0, stroff = 0, le_vm = 0, le_off = 0;
    if (!fe_stock_mh) return 0;
    ncmds = fe_stock_mh[4];
    lc = (const unsigned char *)fe_stock_mh + 28;
    for (k = 0; k < ncmds; k++) {
        const unsigned *cmd = (const unsigned *)lc;
        if (cmd[0] == 2) { symoff = cmd[2]; nsyms = cmd[3]; stroff = cmd[4]; }           /* LC_SYMTAB */
        else if (cmd[0] == 1 && gles_streq((const char *)lc + 8, "__LINKEDIT")) { le_vm = cmd[6]; le_off = cmd[8]; }
        lc += cmd[1];
    }
    if (!nsyms || !le_vm) return 0;
    {
        const unsigned char *le = (const unsigned char *)(unsigned long)(le_vm + fe_stock_slide);
        const unsigned char *syms = le + (symoff - le_off);
        const char *strs = (const char *)le + (stroff - le_off);
        for (k = 0; k < nsyms; k++) {
            const unsigned char *nl = syms + 12 * k;
            const char *sym = strs + fe_u32(nl);
            unsigned value = fe_u32(nl + 8), desc = nl[6] | nl[7] << 8;
            if ((nl[4] & 0x0e) != 0x0e || !value || sym[0] != '_' || !gles_streq(sym + 1, name)) continue;   /* N_SECT */
            return (void *)(unsigned long)((value + fe_stock_slide) | ((desc & 0x0008) ? 1 : 0));   /* N_ARM_THUMB_DEF */
        }
    }
    return 0;
}

/* `path`'s Mach-O header as the shared cache maps it (setting fe_stock_slide), and its __TEXT (*base 0 if none). */
static const unsigned *fe_cache_image(const char *path, const char **base, unsigned long *size)
{
    unsigned long long start = 0;
    const unsigned char *c;
    unsigned moff, ioff, icount, i, slide;
    *base = 0;
    if (syscall(294, &start) != 0 || !start || start >> 32) return 0;
    c = (const unsigned char *)(unsigned long)start;
    if (c[0] != 'd' || c[1] != 'y' || c[2] != 'l' || c[3] != 'd' || c[4] != '_' || c[5] != 'v' || c[6] != '1') return 0;
    moff = fe_u32(c + 0x10); ioff = fe_u32(c + 0x18); icount = fe_u32(c + 0x1c);
    slide = (unsigned)start - fe_u32(c + moff);                /* mapping 0's address: the cache's unslid base */
    for (i = 0; i < icount; i++) {
        const unsigned char *img = c + ioff + 32 * i;
        const unsigned *mh;
        const unsigned char *lc;
        unsigned k, ncmds;
        if (!gles_streq((const char *)c + fe_u32(img + 24), path)) continue;
        mh = (const unsigned *)(unsigned long)(fe_u32(img) + slide);
        if (mh[0] != 0xfeedface) return 0;
        fe_stock_slide = slide;
        ncmds = mh[4];
        lc = (const unsigned char *)mh + 28;
        for (k = 0; k < ncmds; k++) {
            const unsigned *cmd = (const unsigned *)lc;
            if (cmd[0] == 1 && gles_streq((const char *)lc + 8, "__TEXT")) {
                *base = (const char *)(unsigned long)(cmd[6] + slide);
                *size = cmd[7];
            }
            lc += cmd[1];
        }
        return mh;
    }
    return 0;
}


static const char *fe_stock_encode(void)
{
    static const char tag[] = "{__GLIFunctionDispatchRec=";
    const char *base;
    unsigned long size = 0;
    fe_stock_mh = fe_cache_image("/System/Library/Frameworks/OpenGLES.framework/OpenGLES", &base, &size);
    return fe_find(base, size, tag, sizeof tag - 1);
}

/* ------------------------------------------------------ what the GPU reports --- */


/* The image at `path` in the shared cache, else the file itself mapped read-only (2.x and 3.x keep the GL engines
 * out of the cache): its bytes in *base (0 if neither), which stay mapped. */
extern int open(const char *, int, ...);
extern int close(int);
extern long long lseek(int, long long, int);
extern void *mmap(void *, unsigned long, int, int, int, long long);
static void fe_image(const char *path, const char **base, unsigned long *size)
{
    int fd;
    long long n;
    void *p;
    if (fe_cache_image(path, base, size) && *base) return;
    *base = 0; *size = 0;
    if ((fd = open(path, 0)) < 0) return;
    n = lseek(fd, 0, 2);
    p = n > 0 && n < (1 << 26) ? mmap(0, (unsigned long)n, 1, 2, fd, 0) : (void *)-1;   /* PROT_READ, MAP_PRIVATE */
    close(fd);
    if (p != (void *)-1) { *base = p; *size = (unsigned long)n; }
}

/* The engine whose strings say what the GPU reports: MBXGLEngine on the MBX, the SGX driver for its name and build,
 * GLEngine for the SGX's extension names and GLSL version. */
#define FE_MBX_ENGINE "/System/Library/Frameworks/OpenGLES.framework/MBXGLEngine.bundle/MBXGLEngine"
#define FE_SGX_ENGINE "/System/Library/Frameworks/OpenGLES.framework/GLEngine.bundle/GLEngine"
/* Firmware caches carry the matching SGX driver. N42 uses 543RC2, N41
 * 543, and the iPad 4 uses 554; looking only for 535 fabricated that identity
 * whenever the actual driver was present under a later name. */
static int fe_sgx_driver(const char **base, unsigned long *size)
{
    static const char *paths[] = {
        "/System/Library/Extensions/IMGSGX535GLDriver.bundle/IMGSGX535GLDriver",
        "/System/Library/Extensions/IMGSGX543RC2GLDriver.bundle/IMGSGX543RC2GLDriver",
        "/System/Library/Extensions/IMGSGX543GLDriver.bundle/IMGSGX543GLDriver",
        "/System/Library/Extensions/IMGSGX554GLDriver.bundle/IMGSGX554GLDriver",
    };
    unsigned i;
    for (i = 0; i < sizeof paths / sizeof paths[0]; i++) {
        fe_image(paths[i], base, size);
        if (*base) return (int)i;
    }
    return -1;
}

/* The GPU this firmware drives, as the column of gles_gpus.h's tables: the MBX (ES 1.1 only) where there is no
 * GLEngine.bundle, else the SGX its driver is for, the 543MP3 where that is a later one than the 535 (the iPhone 5's;
 * the iPad 4's 554 takes the 543's column too) and the 535 on every other SGX board (iPhone 3GS, iPod touch 3G and
 * 4G, iPhone 4, iPad), in an ES 1.1 or an ES 2.0 context. */
static int fe_gpu(void *gc)
{
    static int sgx = -1;
    if (!fe_es2()) return FE_MBX;
    if (sgx < 0) {
        const char *base;
        unsigned long size;
        sgx = fe_sgx_driver(&base, &size) > 0 ? FE_543_1 : FE_SGX1;
    }
    return sgx + (gc && ((GuestGC *)gc)->api == 2);                     /* FE_SGX2, FE_543_2 */
}

/* The first C string in [text, text + size) that starts with `prefix` (at a string's start), or 0. */
static const char *fe_cstring(const char *text, unsigned long size, const char *prefix)
{
    unsigned long n = slen(prefix), off = 0;
    const char *p;
    while (off < size && (p = fe_find(text + off, size - off, prefix, n))) {
        if (p == text || p[-1] == 0) return p;
        off = (unsigned long)(p - text) + 1;
    }
    return 0;
}

static unsigned fe_caps;   /* GLES_OP_CAPABILITIES, read with the first glGetString */

/* GL_VERSION: the SGX driver's own ("OpenGL ES 2.0 IMGSGX535-63.24"; 7.x keeps only the build, "IMGSGX535-97.7",
 * and GLEngine puts it together the same way), MBXGLEngine's ("OpenGL ES-CM 1.1 (48)"), or the bare version. */
static const char *fe_version(char *out, unsigned cap, int gpu, const char *text, unsigned long size)
{
    const char *v = FE_ES2(gpu) ? "OpenGL ES 2.0" : "OpenGL ES-CM 1.1", *b;
    unsigned n = 0, k;
    if (gpu == FE_MBX) return (b = fe_cstring(text, size, v)) ? b : v;
    const char *search = text, *end = text ? text + size : 0;
    unsigned long left = size;
    for (;;) {
        if (!(b = fe_find(search, left, "IMGSGX", 6))) return v;
        const char *p = b + 6;
        while (p < end && ((*p >= '0' && *p <= '9') ||
               (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z'))) p++;
        if (p < end && end - p >= 2 && *p == '-' && p[1] >= '0' && p[1] <= '9') break;
        search = b + 6;
        left = (unsigned long)(end - search);
    }
    for (k = 0; v[k] && n + 1 < cap; k++) out[n++] = v[k];
    if (n + 1 < cap) out[n++] = ' ';
    for (k = 0; b + k < text + size && b[k] && n + 1 < cap; k++) out[n++] = b[k];
    out[n] = 0;
    return out;
}

/* glGetString, answered here (the caller reads the bytes, and this image and the engines are guest memory) as the
 * device's GPU answers, each string read once per column. */
static const char *fe_getString(void *gc, unsigned name)
{
    static char ext[FE_NGPU][1024], ver[FE_NGPU][64];
    static const char *renderer[FE_NGPU], *version[FE_NGPU], *glsl;
    int gpu = fe_gpu(gc);
    if (!renderer[gpu]) {
        const char *text, *drv;
        unsigned long size, dsize;
        fe_image(gpu == FE_MBX ? FE_MBX_ENGINE : FE_SGX_ENGINE, &text, &size);
        fe_caps = (unsigned)qc(GLES_OP_CAPABILITIES, gc, 0, A(0));
        fe_extensions(ext[gpu], sizeof ext[gpu], gpu, fe_caps, text, size);
        if (FE_ES2(gpu) && fe_names(text, size, "GL_EXT_shader_framebuffer_fetch") &&
            (fe_caps & GLES_CAP_FRAMEBUFFER_FETCH))
            w("[gles] coherent framebuffer fetch enabled by renderer capability\n");
        if (gpu != FE_MBX) {
            if (!glsl && !(glsl = fe_cstring(text, size, "OpenGL ES GLSL ES 1.0"))) glsl = "OpenGL ES GLSL ES 1.00";
            fe_sgx_driver(&drv, &dsize);
            text = drv; size = dsize;
        }
        version[gpu] = fe_version(ver[gpu], sizeof ver[gpu], gpu, text, size);
        if (!(renderer[gpu] = fe_cstring(text, size, "PowerVR ")))
            renderer[gpu] = gpu == FE_MBX ? "PowerVR MBXLite with VGPLite" :
                            gpu >= FE_543_1 ? "PowerVR SGX 543" : "PowerVR SGX 535";
    }
    switch (name) {
    case 0x1F00: return "Imagination Technologies";
    case 0x1F01: return renderer[gpu];
    case 0x1F02: return version[gpu];
    case 0x1F03: return ext[gpu];
    case 0x8B8C: if (FE_ES2(gpu)) return glsl;                 /* SHADING_LANGUAGE_VERSION: ES 2.0 only */
                 /* fall through */
    default:     return "";
    }
}

/* {GC, table}: 5.x QuartzCore and CoreImage load the engine's context from word 0 and call field k through word
 * 1 + k with it as the first argument (9B206 QuartzCore 0x32662ad2..0x32662ae8; docs/ipad1/gles-public-seam.md). */
static void **fe_macro(GuestGC *gc, void ***cache)
{
    static int layout = -1;
    unsigned n;
    void **m;
    if (*cache) return *cache;
    if (layout < 0) {
        gles_stock_encode = fe_stock_encode();
        gles_export_lookup = fe_stock_symbol;
        layout = gles_stock_encode != 0;
        if (!layout) w("[gles] no __GLIFunctionDispatchRec @encode in the shared cache's OpenGLES: no macro context\n");
    }
    if (!layout) {
        refused("eagl:", "macro-context", ~0u);
        return 0;
    }
    n = gles_discover();
    if (!n || !(m = calloc(1 + n, sizeof *m))) return 0;
    m[0] = gc;
    gles_fill(m + 1, fe_hand);
    *cache = m;
    fe_ca_path("macro context");
    return m;
}

/* Cache-optimized clients can branch directly to the stock GL trampolines,
 * even when dyld loads this framework as their OpenGLES dependency. Publish
 * the same current GC and discovered dispatch table for those calls too.
 * Accept only a complete, independently cross-checked trampoline shape;
 * unknown ABIs retain the existing public/macro-context path. */
static int fe_native_dispatch(const unsigned char *p, unsigned slot,
                              unsigned *key, unsigned *gc_word)
{
    unsigned at = 16;
    /* Later engines return through an IT block when the TLS context is null,
     * instead of branching around an early return. Keep validating the entire
     * load/dispatch tail and its independently discovered named slot. */
    if ((p[14] | p[15] << 8) == 0x2b00 &&
        (p[16] | p[17] << 8) == 0xbf08 &&
        (p[18] | p[19] << 8) == 0x4770) at = 20;
    unsigned tls = p[12] | p[13] << 8;
    unsigned load_gc = p[at] | p[at + 1] << 8;
    unsigned target = p[at + 4] | p[at + 5] << 8;
    if (fe_u32(p + 4) != 0x0f70ee1d || fe_u32(p + 8) != 0x0003f020 ||
        (tls & 0xf83f) != 0x6803 || (load_gc & 0xf83f) != 0x6818 ||
        (p[at + 2] | p[at + 3] << 8) != 0xf8d3 || (target >> 12) != 3 ||
        (p[at + 6] | p[at + 7] << 8) != 0x4718) return 0;
    unsigned tls_offset = ((tls >> 6) & 31) * 4;
    unsigned gc_offset = ((load_gc >> 6) & 31) * 4;
    if (!tls_offset || slot > 1024 || (gc_offset != 12 && gc_offset != 16) ||
        (target & 0xfff) != gc_offset + 4 + slot * 4) return 0;
    *gc_word = gc_offset / 4;
    *key = tls_offset / 4;
    return 1;
}

static void fe_native_layout(void)
{
    const unsigned char *p;
    gles_stock_encode = fe_stock_encode();
    if (!gles_stock_encode) return;
    gles_export_lookup = fe_stock_symbol;
    if (!gles_discover()) return;
    void *symbol = fe_stock_symbol("glGetIntegerv");
    if (!symbol || !((unsigned long)symbol & 1)) return;
    p = (const unsigned char *)((unsigned long)symbol & ~1UL);
    int slot = gles_slot_of(GLES_ID_glGetIntegerv);
    unsigned key, gc_word;
    if (slot < 0 || !fe_native_dispatch(p, (unsigned)slot, &key, &gc_word)) return;
    fe_native_gc_word = gc_word;
    fe_native_key = key;
}

static void fe_native_current(fe_cur_t *c, GuestGC *gc)
{
    static int noted, allowed = -1;
    /* The A6's host only (GLES_CAP_NATIVE_DISPATCH): elsewhere cached callers stay the no-ops they were qualified as. */
    if (gc && allowed < 0) allowed = (qc(GLES_OP_CAPABILITIES, gc, 0, A(0)) & GLES_CAP_NATIVE_DISPATCH) != 0;
    if (allowed <= 0) return;
    if (gc) pthread_once(&fe_native_once, fe_native_layout);
    if (!fe_native_key) return;
    if (!gc) {
        if (pthread_getspecific(fe_native_key) == c->native)
            pthread_setspecific(fe_native_key, 0);
        return;
    }
    if (!c->native) {
        c->native = calloc(fe_native_gc_word + 1 + gli.n, sizeof(void *));
        if (!c->native) return;
        gles_fill(c->native + fe_native_gc_word + 1, fe_hand);
    }
    c->native[fe_native_gc_word] = gc;
    if (pthread_setspecific(fe_native_key, c->native)) {
        refused("eagl:", "native-current-context", ~0u);
    } else if (!noted++) {
        w("[gles] native cached GL dispatch active (thread slot ");
        wd(fe_native_key);
        w(", GC offset ");
        wd(fe_native_gc_word * 4);
        w(")\n");
    }
}

/* ------------------------------------------------------------------------- EAGL --- */

void EAGLGetVersion(unsigned *major, unsigned *minor);
void EAGLGetVersion(unsigned *major, unsigned *minor)          /* 1.0 on every build (8C148 0x355576c0) */
{
    if (major) *major = 1;
    if (minor) *minor = 0;
}

/* 2.x: the stock one is a breakpoint target its SetError calls; nothing calls ours. */
void opengl_error_break(void);
void opengl_error_break(void) {}

/* 4.x+: QuartzCore's memory-warning hook. The stock one asks the SGX kext to recycle memory (level > 1: a CF
 * property on its IOService) and says whether it did; there is no such kext here, and nothing to recycle. */
int EAGLMemoryNotificationRecycling(int level);
int EAGLMemoryNotificationRecycling(int level) { (void)level; return 0; }

/* 3.x-5.x exports no image of any firmware read imports (gles-public-seam.md): counted refusals. */
#define FE_UNUSED(name) int name(void); int name(void) { refused("eagl:", #name, ~0u); return 0; }
FE_UNUSED(GLCBackDispatch)
FE_UNUSED(GLCFrontDispatch)
FE_UNUSED(GLCGetProfilerStorage)
FE_UNUSED(GLCRestoreDispatch)
FE_UNUSED(GLCRestoreDispatchFunction)
FE_UNUSED(GLCSelectDispatchBounded)
FE_UNUSED(GLCSelectDispatchFunction)
FE_UNUSED(GLCSetProfilerStorage)
FE_UNUSED(GLCSetCompilationPerformanceCallback)   /* 7.x */

typedef signed char BOOL;
typedef unsigned NSUInteger;
@class NSString;

__attribute__((objc_root_class))
@interface NSObject { Class isa; }
+ (id)alloc;
- (id)init;
- (void)dealloc;
- (id)retain;
- (id)copy;
- (void)release;
- (BOOL)respondsToSelector:(SEL)sel;
- (BOOL)isEqual:(id)other;
- (BOOL)boolValue;
- (id)objectForKey:(id)key;
- (id)drawableProperties;
- (void *)nativeWindow;
@end

NSString *const kEAGLDrawablePropertyRetainedBacking = @"EAGLDrawablePropertyRetainedBacking";
NSString *const kEAGLDrawablePropertyColorFormat = @"EAGLDrawablePropertyColorFormat";
NSString *const kEAGLColorFormatRGB565 = @"EAGLColorFormat565";
NSString *const kEAGLColorFormatRGBA8 = @"EAGLColorFormatRGBA8";
NSString *const kEAGLContextPropertyAccelerated = @"EAGLContextPropertyAccelerated";
NSString *const kEAGLContextPropertySharegroup = @"EAGLContextPropertySharegroup";
NSString *const kEAGLContextPropertyClientRetainRelease = @"EAGLContextPropertyClientRetainRelease";
/* 7.x */
NSString *const kEAGLColorFormatSRGBA8 = @"EAGLColorFormatSRGBA8";
/* iOS10 exports these descriptors even on devices using ordinary BGRA8
 * drawables. Their exact strings are from the original14G61 OpenGLES image.
 * Exporting a descriptor does not advertise an XR10 EGL configuration: this
 * front end still exposes only its qualified8-bit/565/4444 configurations. */
NSString *const kEAGLColorFormatSRGB_XR10 = @"EAGLColorFormatSRGB_XR10";
NSString *const kEAGLColorFormatSRGB_XR10_A8_2P = @"EAGLColorFormatSRGB_XR10_A8_2P";
NSString *const kEAGLColorFormatSRGBA_XR10_64BPP = @"EAGLColorFormatSRGBA_XR10_64BPP";
NSString *const kEAGLColorFormatRGBA_XR10_64BPP = @"EAGLColorFormatRGBA_XR10_64BPP";

NSString *const kEAGLContextPropertySharedWithCompute = @"EAGLContextPropertySharedWithCompute";
NSString *const kEAGLContextPropertyVisibleInDebugTools = @"EAGLContextPropertyVisibleInDebugTools";

__attribute__((visibility("default")))
@interface EAGLSharegroup : NSObject { @public void *_private; NSUInteger _api; }
@end

@implementation EAGLSharegroup
- (id)init
{
    if (!(self = [super init])) return 0;
    fe_hello();
    if (!GLESCreateSharegroup(&_private)) { [self release]; return 0; }
    return self;
}
/* 3.x's and 4.x/5.x's internal initializers (QuartzCore makes its groups with -init). */
- (id)initWithAPI:(NSUInteger)api { if ((self = [self init])) _api = api; return self; }
- (id)initWithAPI:(NSUInteger)api require_acceleration:(BOOL)accel { (void)accel; return [self initWithAPI:api]; }
- (id)initWithAPI:(NSUInteger)api sharedWithCompute:(BOOL)compute { (void)compute; return [self initWithAPI:api]; }
/* 5.x GLKit's question; the stock one answers the first word of the group's private block.
 * ponytail: the API of the group's first context, taken to be that word; a mask if a caller turns out to need one */
- (NSUInteger)APIs { return _api; }
/* 5.x OpenCL's: libGFXShared state, which this front end never makes. */
- (void *)getGLIShared { refused("eagl:", "getGLIShared", ~0u); return 0; }
- (void)dealloc
{
    if (_private) GLESDestroySharegroup(_private);
    [super dealloc];
}
@end

struct eagl_private { GuestGC *gc; EAGLSharegroup *sharegroup; NSUInteger api; void **macro; id debug_label; };

__attribute__((visibility("default")))
@interface EAGLContext : NSObject { @public struct eagl_private *_private; }
- (id)initWithAPI:(NSUInteger)api sharegroup:(EAGLSharegroup *)sharegroup;
@end

@implementation EAGLContext
- (id)initWithAPI:(NSUInteger)api { return [self initWithAPI:api sharegroup:0]; }

/* API 1 everywhere, 2 where the firmware has the SGX engine; the stock init answers anything else with nil. */
- (id)initWithAPI:(NSUInteger)api sharegroup:(EAGLSharegroup *)sharegroup
{
    if (!(self = [super init])) return 0;
    if ((api != 1 && !(api == 2 && fe_es2())) || !(_private = calloc(1, sizeof *_private))) { [self release]; return 0; }
    _private->api = api;
    _private->sharegroup = sharegroup ? [sharegroup retain] : [[EAGLSharegroup alloc] initWithAPI:api];
    if (!_private->sharegroup ||
        !(_private->gc = fe_new_gc(_private->sharegroup->_private, 0, api))) {
        [self release];
        return 0;
    }
    if (!_private->sharegroup->_api) _private->sharegroup->_api = api;
    return self;
}

/* 3.1+: the compositor's (QuartzCore, CoreImage): {kEAGLContextPropertySharegroup, ...Accelerated,
 * ...ClientRetainRelease}. Every context here is the host's, so only the sharegroup matters. */
- (id)initWithAPI:(NSUInteger)api properties:(id)props
{
    id sg = props ? [props objectForKey:kEAGLContextPropertySharegroup] : 0;
    return [self initWithAPI:api sharegroup:sg];
}
- (id)initWithAPI:(NSUInteger)api sharedWithCompute:(BOOL)compute { (void)compute; return [self initWithAPI:api]; }

- (void)dealloc
{
    if (_private) {
        fe_cur_t *cur = fe_cur(0);
        if (cur && cur->owner == self) fe_set_current(0, 0, 0, 0, 0);
        if (_private->gc) {
            ca_view_t *v = ca_view_for_gc(_private->gc, 0);
            if (v) fe_own(v, 0);
            fe_destroy_gc(_private->gc);
        }
        free(_private->macro);
        [_private->debug_label release];
        [_private->sharegroup release];
        free(_private);
    }
    [super dealloc];
}

/* The stock one retains the new context and releases the old (0x3128dbd8). */
+ (BOOL)setCurrentContext:(EAGLContext *)context
{
    fe_cur_t *cur = fe_cur(0);
    EAGLContext *old = cur && !cur->is_egl ? cur->owner : 0;
    if (context == old) return 1;
    if (context) {
        [context retain];
        fe_set_current(context->_private->gc, context, 0, 0, 0);
    } else {
        fe_set_current(0, 0, 0, 0, 0);
    }
    [old release];
    return 1;
}

+ (EAGLContext *)currentContext
{
    fe_cur_t *cur = fe_cur(0);
    return cur && !cur->is_egl ? cur->owner : 0;
}

- (NSUInteger)API { return _private->api; }
- (EAGLSharegroup *)sharegroup { return _private->sharegroup; }

/* iOS 8 CoreImage labels its internal contexts during UIKit startup.
 * Keep a copied diagnostic label; it does not change rendering state. */
- (void)setDebugLabel:(NSString *)label
{
    id next = [label copy];
    [_private->debug_label release];
    _private->debug_label = next;
}
- (NSString *)debugLabel { return _private->debug_label; }

/* The drawable's -nativeWindow and its color format (kEAGLColorFormatRGBA8 when it names none, as EAGL defaults);
 * a nil drawable releases the storage. */
- (BOOL)renderbufferStorage:(NSUInteger)target fromDrawable:(id)drawable
{
    void *win = 0;
    unsigned gl_format = 0x8058;                                        /* GL_RGBA8_OES */
    (void)target;
    if (drawable && [drawable respondsToSelector:@selector(drawableProperties)]) {
        id format = [[drawable drawableProperties] objectForKey:kEAGLDrawablePropertyColorFormat];
        if ([format isEqual:kEAGLColorFormatRGB565]) gl_format = 0x8D62;    /* GL_RGB565_OES */
        if ([format isEqual:kEAGLColorFormatSRGB_XR10] || [format isEqual:kEAGLColorFormatSRGB_XR10_A8_2P] ||
            [format isEqual:kEAGLColorFormatSRGBA_XR10_64BPP] || [format isEqual:kEAGLColorFormatRGBA_XR10_64BPP]) {
            refused("eagl:", "XR10 drawable", ~0u);
            return 0;
        }
    }
    if (drawable && (![drawable respondsToSelector:@selector(nativeWindow)] || !(win = [drawable nativeWindow]))) {
        refused("eagl:", "drawable", ~0u);
        return 0;
    }
    return fe_bind_layer(_private->gc, win, gl_format) != 0;
}

- (BOOL)presentRenderbuffer:(NSUInteger)target
{
    (void)target;
    return fe_present(_private->gc) != 0;
}

/* An IOSurface (2.x: a CoreSurfaceBuffer) as a texture's image or as the renderbuffer's storage; nil detaches. The
 * orientation flag is the stock engine's own business: the host binds surfaces in their memory order. */
- (BOOL)attachImage:(NSUInteger)target toCoreSurface:(void *)surface invertedRender:(BOOL)inverted
{
    (void)inverted;
    fe_ca_path("attachImage:toCoreSurface:invertedRender:");
    if (target == 0x8D41) return fe_attach_renderbuffer(_private->gc, surface);
    return GLESBindCoreSurface(_private->gc, target, surface) != 0;
}

/* 4.2.1+: the same for a texture, with the GL layout of a surface that carries no pixel format. */
- (BOOL)texImageIOSurface:(void *)surface target:(NSUInteger)target internalFormat:(NSUInteger)ifmt
                    width:(NSUInteger)width height:(NSUInteger)height format:(NSUInteger)format type:(NSUInteger)type
                    plane:(NSUInteger)plane invert:(BOOL)invert
{
    (void)ifmt; (void)invert;
    fe_ca_path("texImageIOSurface:");
    return GLESBindCoreSurfaceAs(_private->gc, target, surface, fe_gl_fourcc(format, type),
                                (int)plane, (unsigned)width, (unsigned)height) != 0;
}

- (void)swapNotification:(void *)fb forTransaction:(unsigned)transaction onLayer:(unsigned)layer
{
    fe_ca_path("swapNotification:");
    fe_swap_signal(_private->gc, fb, transaction, layer);
}

/* 3.2+: the same notification with the framebuffer's ID (IOMobileFramebufferGetID) instead of the framebuffer, or (4.x)
 * an IOSurfaceAccelerator's ID and a token fe_cond_xfer handed out. The one framebuffer a process can name is the main
 * display's; any other ID is a counted refusal. */
- (void)sendNotification:(unsigned)fbid forTransaction:(unsigned)transaction onLayer:(unsigned)layer
{
    void *fb = 0;
    unsigned id = 0;
    fe_ca_path("sendNotification:");
    qc(GLES_ID_glFinish, _private->gc, 0, A(0));       /* the frame is drawn: a scaler transfer may read it */
    if (fe_release_xfer(fbid, transaction)) return;
    if (fe_iomfb() && p_fbGetMain && p_fbGetID) {
        p_fbGetMain(&fb);
        if (fb && (p_fbGetID(fb, &id) != 0 || id != fbid)) fb = 0;
    }
    if (!fb) {
        qc(GLES_ID_glFinish, _private->gc, 0, A(0));
        refused("eagl:", "send-notification-id", ~0u);
        return;
    }
    fe_swap_signal(_private->gc, fb, transaction, layer);
}

/* The stock engines keep a few of these for their own rendering; none changes what the host draws. */
- (BOOL)setParameter:(unsigned)pname to:(const int *)value { (void)pname; (void)value; return 1; }
- (BOOL)getParameter:(unsigned)pname to:(int *)value { (void)pname; (void)value; return 0; }

/* 5.x: {GC, this firmware's dispatch table} (fe_macro); 6.x's QuartzCore asks with a lower-case g. */
- (void *)GetMacroContextPrivate { return fe_macro(_private->gc, &_private->macro); }
- (void *)getMacroContextPrivate { return fe_macro(_private->gc, &_private->macro); }
@end

void *EAGLGetCurrentMacroContextPrivate(void);
void *EAGLGetCurrentMacroContextPrivate(void)
{
    EAGLContext *c = [EAGLContext currentContext];
    return c ? [c GetMacroContextPrivate] : 0;
}

/* The engine's context of an EAGLContext (the stock one's is its private block's +0xc: here the GC). */
void *GLIContextFromEAGLContext(EAGLContext *c);
void *GLIContextFromEAGLContext(EAGLContext *c) { return c ? c->_private->gc : 0; }

/* From iOS 9 launchd takes DYLD_INSERT_LIBRARIES out of the apps' jobs, so nothing inserts it_typein there. This
 * library is in every app, and opens it where the device has it (once: dyld keeps one image of a file). */
__attribute__((constructor)) static void fe_open_typein(void)
{
    static const char typein[] = "/usr/lib/it_typein.dylib";
    if (!access(typein, 0)) dlopen(typein, RTLD_NOW);
}
