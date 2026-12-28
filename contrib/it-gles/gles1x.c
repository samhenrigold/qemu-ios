/*
 * The iPhone OS 1.x OpenGLES front end over the shared guest core (mbxshim.c). LayerKit renders through EGL and
 * CoreSurface; 1.x has no EAGL and the old ObjC runtime, so this is plain C and exports opengles-1x.exports. 2.x on
 * use contrib/gles-public/opengles.c.
 *
 * Nothing runs at load; the first context reports the transport protocol. Built by build-gles1x.sh.
 */
#include "mbxshim.c"

#include <pthread.h>

/* 1.x's MBX: its OpenGLES's extension list and limits (gles_gpus.h). */
static int fe_gpu(void *gc);
#include "gles_gpus.h"
static int fe_gpu(void *gc) { (void)gc; return FE_MBX1; }

#define GLES_FN(n, f, id, argc, fl) GLES_ROW_##n,
enum {
#include "../../include/hw/arm/guest-services/gles-names.h"
};
#undef GLES_FN

/* ------------------------------------------------------------ the current context --- */

/* Per thread: the GC gl* calls go to, and the egl context it belongs to, for eglGetCurrentContext. */
typedef struct { GuestGC *gc; void *owner; int is_egl; void *draw, *read; } fe_cur_t;
static pthread_key_t fe_key;
static pthread_once_t fe_once = PTHREAD_ONCE_INIT;
static void *fe_hand[GLES_N_HAND];

static void fe_key_init(void) { pthread_key_create(&fe_key, free); }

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
    c->gc = gc; c->owner = owner; c->is_egl = is_egl; c->draw = draw; c->read = read;
}

static GuestGC *fe_gc(void)
{
    fe_cur_t *c = fe_cur(0);
    return c ? c->gc : 0;
}

/* The first context: hello, and what this front end found. */
static void fe_hello(void)
{
    static int done;
    long long hello;
    unsigned n = 0, hand = 0;
    if (done) return;
    done = 1;
    gles_layout_reset();
    gles_hand_table(fe_hand);
    fe_hand[GLES_ID_glGetIntegerv] = (void *)fe_getIntegerv;
    fe_hand[GLES_ID_glGetFloatv] = (void *)fe_getFloatv;
    fe_hand[GLES_ID_glGetBooleanv] = (void *)fe_getBooleanv;
    hello = gles_hello();
#define GLES2X_FWD(export, row) n++; if (gles_fns[GLES_ROW_##row].id < GLES_N_HAND && fe_hand[gles_fns[GLES_ROW_##row].id]) hand++;
#include "gles2x_exports.h"
#undef GLES2X_FWD
    w("[gles] dispatch layout from export names (1.x/2.x OpenGLES is the driver): "); wd(n);
    w(" gl exports, "); wd(hand); w(" to hand thunks, "); wd(n - hand);
    w(" forwarded (name table version "); wx(GLES_NAMES_VERSION); w("), host protocol ");
    wd((unsigned)(hello & 0xff)); w("\n");
    if (hello < 0 || (hello & 0xff) != GLES_HELLO_PROTO) {
        w("[gles] the host speaks another wire protocol: GL calls may go astray\n");
        refused("hello:", "protocol", ~0u);
    }
}

static void fe_destroy_gc(GuestGC *gc) { GLESDestroyGC(gc); }
static int fe_bind_layer(GuestGC *gc, void *drawable, unsigned format)
{
    return GLESBindView(gc, drawable, (void *)(unsigned long)format, 0);
}
static int fe_present(GuestGC *gc) { return GLESPresentView(gc, 0); }
static void fe_ca_path(const char *how) { (void)how; }
#include "fe_shared.c.inc"

/* The core's strings, but GL_EXTENSIONS is 1.x's own list (1.0's and 1.1.4's OpenGLES build the same one), of
 * which the bridge implements all: APPLE_texture_rectangle is the core's BindCoreSurface target, which the host
 * samples as GL_TEXTURE_RECTANGLE. */
const char *glGetString(unsigned name);
const char *glGetString(unsigned name)
{
    static char ext[512];
    GuestGC *gc = fe_gc();
    if (!gc) return 0;
    if (name != 0x1F03) return (const char *)(unsigned long)GL(gc, glGetString, name);
    if (!ext[0]) fe_extensions(ext, sizeof ext, FE_MBX1, 0, 0, 0);
    return ext;
}

/* 1.x only: an ARB vertex-program entry point with no ES 1.1 row (nothing on the device imports it;
 * LayerKit does not). A counted refusal, so a caller shows up in gles-rejects. */
void glVertexAttribPointerARB(unsigned index, int size, unsigned type, unsigned char norm, int stride,
                              const void *ptr);
void glVertexAttribPointerARB(unsigned index, int size, unsigned type, unsigned char norm, int stride,
                              const void *ptr)
{
    (void)index; (void)size; (void)type; (void)norm; (void)stride; (void)ptr;
    refused("gl:", "VertexAttribPointerARB", ~0u);
}

/* 1.x only: (dpy, surface, ...) -> EGLBoolean, the egl form of 2.x's -swapNotification:forTransaction:
 * onLayer:, which only prints that it is unimplemented. Nothing on 1.x imports it. */
EGLBoolean eglSwapNotification(void *dpy, void *surface, unsigned a, unsigned b);
EGLBoolean eglSwapNotification(void *dpy, void *surface, unsigned a, unsigned b)
{
    (void)a; (void)b;
    if (dpy != FE_DISPLAY) return egl_fail(EGL_BAD_DISPLAY);
    return egl_surf(surface) ? 1 : egl_fail(EGL_BAD_SURFACE);
}

/* ------------------------------------------------------------------------- EAGL --- */

void EAGLGetVersion(unsigned *major, unsigned *minor);
void EAGLGetVersion(unsigned *major, unsigned *minor) { *major = 1; *minor = 0; }   /* 0x3128d734 */

/* The stock one is a breakpoint target its SetError calls; nothing calls ours. */
void opengl_error_break(void);
void opengl_error_break(void) {}

