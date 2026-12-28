/*
 * OpenGL ES high-level emulation: the iOS host context for gles-host.c.
 *
 * An offscreen FBO in a bare EAGLContext, with an IOSurface for its color attachment: a present is a copy into the
 * guest's own surface, so no CAEAGLLayer or window is needed.
 *
 * C and objc_msgSend, not an .m file: any Objective-C source in qemu-system-arm makes meson link it with
 * objc_LINKER, and configure writes no objc_link_args, so the iOS build's --extra-ldflags would vanish.
 *
 * EAGL's current context is thread-local: QC_GLES requests arrive on the vCPU thread, and no other thread touches
 * GL.
 *
 * Copyright (c) 2026 the qemu-ios contributors.
 */

#include "qemu/osdep.h"

#include <objc/message.h>
#include <objc/runtime.h>

#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurfaceRef.h>

bool gles_eagl_context_create(void);
void gles_eagl_make_current(void);
bool gles_eagl_iosurface_bind(uint32_t width, uint32_t height,
                              unsigned long target,
                              unsigned long internal_format,
                              unsigned long format, unsigned long type);
void *gles_eagl_iosurface_lock(size_t *stride);
void gles_eagl_iosurface_unlock(void);

/* EAGLRenderingAPI, from <OpenGLES/EAGL.h>. ES 1.1: a 2.0 context has no fixed-function pipeline. */
#define EAGL_RENDERING_API_GLES1 1

/* objc_msgSend must be cast to the exact signature of the method on arm64. */
typedef id (*msg_id_t)(id, SEL);
typedef id (*msg_id_ul_t)(id, SEL, unsigned long);
typedef BOOL (*msg_bool_id_t)(id, SEL, id);
typedef void (*msg_void_t)(id, SEL);
typedef BOOL (*msg_bool_sel_t)(id, SEL, SEL);

/* -[EAGLContext texImageIOSurface:target:internalFormat:width:height:format:type:plane:]. The last two of its ten
 * arguments land on the stack, so the types must match the method's exactly. */
typedef BOOL (*msg_teximage_t)(id, SEL, IOSurfaceRef, unsigned long,
                               unsigned long, uint32_t, uint32_t,
                               unsigned long, unsigned long, uint32_t);

/* Never released: the context lives as long as the process. */
static id gles_ctx;
static Class gles_eagl_class;

bool gles_eagl_context_create(void)
{
    id fresh;

    if (gles_ctx) {
        return true;
    }

    /* Linked against OpenGLES.framework, so this fails only once Apple withdraws the class. */
    gles_eagl_class = objc_getClass("EAGLContext");
    if (!gles_eagl_class) {
        fprintf(stderr, "[gles] no EAGLContext class; the guest will fall "
                "back to software GL\n");
        return false;
    }

    /* [[EAGLContext alloc] initWithAPI:kEAGLRenderingAPIOpenGLES1] */
    fresh = ((msg_id_t)objc_msgSend)((id)gles_eagl_class,
                                     sel_registerName("alloc"));
    gles_ctx = fresh ?
        ((msg_id_ul_t)objc_msgSend)(fresh, sel_registerName("initWithAPI:"),
                                    EAGL_RENDERING_API_GLES1) : NULL;
    if (!gles_ctx) {
        /* initWithAPI: answers nil for an API level the OS no longer has. */
        fprintf(stderr, "[gles] EAGL ES 1.1 context unavailable on this OS; "
                "the guest will fall back to software GL\n");
        return false;
    }

    /* [EAGLContext setCurrentContext:ctx] */
    if (!((msg_bool_id_t)objc_msgSend)((id)gles_eagl_class,
                                       sel_registerName("setCurrentContext:"),
                                       gles_ctx)) {
        fprintf(stderr, "[gles] EAGL setCurrentContext failed\n");
        ((msg_void_t)objc_msgSend)(gles_ctx, sel_registerName("release"));
        gles_ctx = NULL;
        return false;
    }

    return true;
}

void gles_eagl_make_current(void)
{
    id cur = ((msg_id_t)objc_msgSend)((id)gles_eagl_class,
                                      sel_registerName("currentContext"));

    if (cur != gles_ctx) {
        ((msg_bool_id_t)objc_msgSend)((id)gles_eagl_class,
                                      sel_registerName("setCurrentContext:"),
                                      gles_ctx);
    }
}

/* ---------------------------------------------------------------- IOSurface */

/* The render target the CPU can read without asking GL: glReadPixels makes a tile-based GPU resolve into driver
 * staging that is then copied again, where an IOSurface's pixels are in mapped memory once the GPU is done.
 *
 * IOSurfaceLock without kIOSurfaceLockAvoidSync waits for the GPU's work on the surface, but only for commands the
 * driver has been given: the caller owes it a glFlush first. */
static IOSurfaceRef gles_surf;

static void gles_dict_set_int(CFMutableDictionaryRef d, CFStringRef key, int v)
{
    CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &v);

    if (n) {
        CFDictionarySetValue(d, key, n);
        CFRelease(n);
    }
}

bool gles_eagl_iosurface_bind(uint32_t width, uint32_t height,
                              unsigned long target,
                              unsigned long internal_format,
                              unsigned long format, unsigned long type)
{
    CFMutableDictionaryRef props;
    SEL sel = sel_registerName("texImageIOSurface:target:internalFormat:"
                               "width:height:format:type:plane:");

    if (!gles_ctx) {
        return false;
    }
    if (gles_surf) {
        /* Bound once, for the life of the process, like the context. */
        return true;
    }

    /* Deprecated since iOS 12: without it gles-host.c presents by glReadPixels. */
    if (!((msg_bool_sel_t)objc_msgSend)(gles_ctx,
                                        sel_registerName("respondsToSelector:"),
                                        sel)) {
        fprintf(stderr, "[gles] EAGL has no texImageIOSurface:; presenting by "
                "readback\n");
        return false;
    }

    props = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
                                      &kCFTypeDictionaryKeyCallBacks,
                                      &kCFTypeDictionaryValueCallBacks);
    if (!props) {
        return false;
    }
    gles_dict_set_int(props, kIOSurfaceWidth, (int)width);
    gles_dict_set_int(props, kIOSurfaceHeight, (int)height);
    gles_dict_set_int(props, kIOSurfaceBytesPerElement, 4);
    /* 'BGRA', CoreAnimation's order in the guest. No kIOSurfaceBytesPerRow: IOSurface picks what the GPU wants. */
    gles_dict_set_int(props, kIOSurfacePixelFormat, 0x42475241);

    gles_surf = IOSurfaceCreate(props);
    CFRelease(props);
    if (!gles_surf) {
        fprintf(stderr, "[gles] IOSurfaceCreate failed; presenting by "
                "readback\n");
        return false;
    }

    /* Binds to whichever texture the caller left bound on `target`, exactly as
     * glTexImage2D would -- this REPLACES that call, it does not accompany it. */
    if (!((msg_teximage_t)objc_msgSend)(gles_ctx, sel, gles_surf, target,
                                        internal_format, width, height,
                                        format, type, 0)) {
        fprintf(stderr, "[gles] texImageIOSurface rejected the surface; "
                "presenting by readback\n");
        CFRelease(gles_surf);
        gles_surf = NULL;
        return false;
    }

    return true;
}

/* The frame's first byte, or NULL if the surface cannot be read (the caller falls back). Rows run bottom-up. */
void *gles_eagl_iosurface_lock(size_t *stride)
{
    void *base;

    if (!gles_surf) {
        return NULL;
    }
    if (IOSurfaceLock(gles_surf, kIOSurfaceLockReadOnly, NULL) != 0) {
        return NULL;
    }
    base = IOSurfaceGetBaseAddress(gles_surf);
    if (!base) {
        IOSurfaceUnlock(gles_surf, kIOSurfaceLockReadOnly, NULL);
        return NULL;
    }
    *stride = IOSurfaceGetBytesPerRow(gles_surf);
    return base;
}

void gles_eagl_iosurface_unlock(void)
{
    if (gles_surf) {
        /* The flags must match the lock's. */
        IOSurfaceUnlock(gles_surf, kIOSurfaceLockReadOnly, NULL);
    }
}
