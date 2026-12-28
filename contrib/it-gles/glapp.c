/*
 * glapp -- the ObjC runtime and GLES calls contrib/it-harness/harness.c (the test app) is built on: an EAGLContext
 * on a real CAEAGLLayer, composited by CoreAnimation.
 *
 * Plain C: the modern linker cannot link libobjc from the 3.1.3 SDK (it reads the dylib's platform as 'unknown'),
 * so the runtime is dlopen'd and classes are built with objc_allocateClassPair. Every objc_msgSend goes through a
 * prototype with its real argument types: the variadic ABI promotes floats, and CGRect and NSTimeInterval pass here.
 */

/* ------------------------------------------------------------------ libc --- */

extern long write(int, const void *, unsigned long);
extern void *dlopen(const char *, int);
extern void *dlsym(void *, const char *);
extern char *dlerror(void);

#ifndef RTLD_NOW
#define RTLD_NOW  2
#endif

static unsigned slen(const char *s) { unsigned n = 0; while (s && s[n]) n++; return n; }
static void w(const char *s) { write(2, s, slen(s)); }

/* -------------------------------------------------------------- ObjC glue --- */

typedef void *id_;
typedef void *SEL_;
typedef void *Class_;

/* CGRect, spelled out. Passing it through a prototype that says exactly this
 * lets the compiler apply AAPCS to it; hand-splitting it into words would have
 * to get the register/stack boundary right by hand. */
typedef struct { float x, y; } Point_;
typedef struct { float w, h; } Size_;
typedef struct { Point_ origin; Size_ size; } Rect_;

static void *(*p_objc_getClass)(const char *);
static void *(*p_sel_registerName)(const char *);
static void *(*p_objc_msgSend)(void *, void *, ...);
static void *(*p_objc_allocateClassPair)(void *, const char *, unsigned long);
static void (*p_objc_registerClassPair)(void *);
static int (*p_class_addMethod)(void *, void *, void *, const char *);
static void *(*p_object_getClass)(void *);

/* objc_msgSend under the shapes we actually send. */
static id_ (*m0)(id_, SEL_);
static id_ (*m1)(id_, SEL_, id_);
static id_ (*m1u)(id_, SEL_, unsigned);
static id_ (*m1s)(id_, SEL_, const char *);
static int (*m2ru)(id_, SEL_, unsigned, id_);
static int (*m1uI)(id_, SEL_, unsigned);
static id_ (*mrect)(id_, SEL_, Rect_);
static id_ (*mtimer)(id_, SEL_, double, id_, SEL_, id_, int);

#define S(n) (p_sel_registerName(n))
#define C(n) (p_objc_getClass(n))

static id_ nsstr(const char *s)
{
    return m1s(C("NSString"), S("stringWithUTF8String:"), s);
}

/* ------------------------------------------------------------------- GL --- */

#define GL_TRIANGLE_STRIP        0x0005
#define GL_FLOAT                 0x1406
#define GL_COLOR_BUFFER_BIT      0x4000
#define GL_VERTEX_ARRAY          0x8074
#define GL_MODELVIEW             0x1700
#define GL_PROJECTION            0x1701
#define GL_RENDERBUFFER_OES      0x8D41
#define GL_FRAMEBUFFER_OES       0x8D40
#define GL_COLOR_ATTACHMENT0_OES 0x8CE0
#define GL_FRAMEBUFFER_COMPLETE_OES 0x8CD5

static void (*p_glClearColor)(float, float, float, float);
static void (*p_glClear)(unsigned);
static void (*p_glViewport)(int, int, int, int);
static void (*p_glColor4f)(float, float, float, float);
static void (*p_glEnableClientState)(unsigned);
static void (*p_glVertexPointer)(int, unsigned, int, const void *);
static void (*p_glDrawArrays)(unsigned, int, int);
static unsigned (*p_glGetError)(void);
static void (*p_glMatrixMode)(unsigned);
static void (*p_glLoadIdentity)(void);
static void (*p_glOrthof)(float, float, float, float, float, float);
static void (*p_glGenRenderbuffersOES)(int, unsigned *);
static void (*p_glBindRenderbufferOES)(unsigned, unsigned);
static void (*p_glGenFramebuffersOES)(int, unsigned *);
static void (*p_glBindFramebufferOES)(unsigned, unsigned);
static void (*p_glFramebufferRenderbufferOES)(unsigned, unsigned, unsigned, unsigned);
static unsigned (*p_glCheckFramebufferStatusOES)(unsigned);

/* ---------------------------------------------------------------- state --- */

#define VIEW_W 240
#define VIEW_H 360

static id_ g_window, g_view, g_ctx;
static unsigned g_rb, g_fb;
static int g_gl_ready;

/* +layerClass, for the metaclass: UIView's -initWithFrame: asks for it while building the layer. */
static Class_ view_layer_class(id_ self, SEL_ cmd)
{
    (void)self; (void)cmd;
    return C("CAEAGLLayer");
}

/* --------------------------------------------------------------- startup --- */

static int resolve_objc(void)
{
    void *o = dlopen("/usr/lib/libobjc.A.dylib", RTLD_NOW);
    if (!o) { w("[glapp] no libobjc\n"); return 0; }

    p_objc_getClass          = dlsym(o, "objc_getClass");
    p_sel_registerName       = dlsym(o, "sel_registerName");
    p_objc_msgSend           = dlsym(o, "objc_msgSend");
    p_objc_allocateClassPair = dlsym(o, "objc_allocateClassPair");
    p_objc_registerClassPair = dlsym(o, "objc_registerClassPair");
    p_class_addMethod        = dlsym(o, "class_addMethod");
    p_object_getClass        = dlsym(o, "object_getClass");

    if (!p_objc_getClass || !p_objc_msgSend || !p_objc_allocateClassPair ||
        !p_class_addMethod || !p_object_getClass) {
        w("[glapp] missing objc symbols\n");
        return 0;
    }

    m0    = (id_ (*)(id_, SEL_))p_objc_msgSend;
    m1    = (id_ (*)(id_, SEL_, id_))p_objc_msgSend;
    m1u   = (id_ (*)(id_, SEL_, unsigned))p_objc_msgSend;
    m1s   = (id_ (*)(id_, SEL_, const char *))p_objc_msgSend;
    m2ru  = (int (*)(id_, SEL_, unsigned, id_))p_objc_msgSend;
    m1uI  = (int (*)(id_, SEL_, unsigned))p_objc_msgSend;
    mrect = (id_ (*)(id_, SEL_, Rect_))p_objc_msgSend;
    mtimer = (id_ (*)(id_, SEL_, double, id_, SEL_, id_, int))p_objc_msgSend;
    return 1;
}

static void *resolve_gl(void)
{
    void *h = dlopen("/System/Library/Frameworks/OpenGLES.framework/OpenGLES",
                     RTLD_NOW);
    if (!h) {
        const char *e = dlerror();
        w("[glapp] dlopen OpenGLES failed ["); w(e ? e : "(null)"); w("]\n");
        return 0;
    }
    p_glClearColor        = dlsym(h, "glClearColor");
    p_glClear             = dlsym(h, "glClear");
    p_glViewport          = dlsym(h, "glViewport");
    p_glColor4f           = dlsym(h, "glColor4f");
    p_glEnableClientState = dlsym(h, "glEnableClientState");
    p_glVertexPointer     = dlsym(h, "glVertexPointer");
    p_glDrawArrays        = dlsym(h, "glDrawArrays");
    p_glGetError          = dlsym(h, "glGetError");
    p_glMatrixMode        = dlsym(h, "glMatrixMode");
    p_glLoadIdentity      = dlsym(h, "glLoadIdentity");
    p_glOrthof            = dlsym(h, "glOrthof");
    p_glGenRenderbuffersOES = dlsym(h, "glGenRenderbuffersOES");
    p_glBindRenderbufferOES = dlsym(h, "glBindRenderbufferOES");
    p_glGenFramebuffersOES  = dlsym(h, "glGenFramebuffersOES");
    p_glBindFramebufferOES  = dlsym(h, "glBindFramebufferOES");
    p_glFramebufferRenderbufferOES = dlsym(h, "glFramebufferRenderbufferOES");
    p_glCheckFramebufferStatusOES  = dlsym(h, "glCheckFramebufferStatusOES");

    if (!p_glClear || !p_glDrawArrays || !p_glBindFramebufferOES ||
        !p_glBindRenderbufferOES) {
        w("[glapp] missing GL symbols\n");
        return 0;
    }
    return h;
}
