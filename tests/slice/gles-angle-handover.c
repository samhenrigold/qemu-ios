/* ANGLE EGL context retention, multi-vCPU handover, main-thread handover, and Metal GPU readback feature override.
 *
 * Keeps a context current on the vCPU thread that used it across traps; another vCPU requests release via
 * async_run_on_cpu (once per holder, without blocking so start_exclusive cannot deadlock); the main thread
 * (snapshot, reset) drains the holder via run_on_cpu; stale let-go callbacks do not disturb a new holder.
 * On Metal, gles_angle_open_display passes EGL_FEATURE_OVERRIDES_ENABLED_ANGLE with
 * copyTextureToBufferForReadOptimization.
 *
 * SLICE:open hw/arm/gles-host-angle.c.inc range #ifndef EGL_FEATURE_OVERRIDES_ENABLED_ANGLE | #ifndef EGL_ANDROID_blob_cache
 * SLICE:open hw/arm/gles-host-angle.c.inc fn gles_angle_open_display
 * SLICE:handover hw/arm/gles-host-angle.c.inc range static CPUState *angle_holder; | #else
 * CFLAGS -pthread
 * PKG glib-2.0
 */
#include <assert.h>
#include <glib.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

typedef int EGLint;
typedef intptr_t EGLAttrib;
typedef unsigned int EGLenum;
typedef unsigned int EGLBoolean;
typedef void *EGLDisplay;
typedef void *EGLContext;
typedef void *EGLSurface;
#define EGL_TRUE 1
#define EGL_FALSE 0
#define EGL_NONE 0x3038
#define EGL_NO_DISPLAY ((EGLDisplay)0)
#define EGL_NO_CONTEXT ((EGLContext)0)
#define EGL_NO_SURFACE ((EGLSurface)0)
typedef EGLDisplay (*PFNEGLGETPLATFORMDISPLAYPROC)(EGLenum, void *, const EGLAttrib *);

/* Fake display opener to inspect the exact EGLAttrib list passed for Metal. */
static bool saw_metal_backend;
static bool saw_read_opt;
static EGLDisplay fake_get_platform_display(EGLenum platform, void *native_display, const EGLAttrib *attrs)
{
    (void)native_display;
    assert(platform == 0x3202 /* EGL_PLATFORM_ANGLE_ANGLE */);
    bool is_metal = false;
    bool has_read_opt = false;
    for (unsigned i = 0; attrs && attrs[i] != EGL_NONE; i += 2) {
        if (attrs[i] == 0x3203 /* EGL_PLATFORM_ANGLE_TYPE_ANGLE */ &&
            attrs[i + 1] == 0x3489 /* EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE */) {
            is_metal = true;
        }
        if (attrs[i] == 0x3466 /* EGL_FEATURE_OVERRIDES_ENABLED_ANGLE */) {
            const char *const *list = (const char *const *)(uintptr_t)attrs[i + 1];
            assert(list != NULL);
            for (unsigned j = 0; list[j]; j++) {
                if (!strcmp(list[j], "copyTextureToBufferForReadOptimization")) {
                    has_read_opt = true;
                }
            }
        }
    }
    if (is_metal) {
        saw_metal_backend = true;
        saw_read_opt = has_read_opt;
    }
    return (EGLDisplay)(uintptr_t)0x1234;
}

static EGLBoolean eglInitialize(EGLDisplay d, EGLint *maj, EGLint *min)
{
    (void)maj;
    (void)min;
    return d != EGL_NO_DISPLAY ? EGL_TRUE : EGL_FALSE;
}

#include "open.h"

/* Fake EGL context & QEMU CPU work queue with real pthreads. */
typedef struct GLESAngleContext {
    EGLContext context;
    EGLSurface surface;
} *CGLContextObj;

typedef struct CPUState {
    int id;
    void (*queued_fn[4])(struct CPUState *, void *);
    void *queued_arg[4];
    unsigned queued_count;
    bool exclusive_waiting;
} CPUState;

typedef void *run_on_cpu_data;
typedef void (*run_on_cpu_func)(CPUState *cpu, run_on_cpu_data data);
#define RUN_ON_CPU_NULL ((run_on_cpu_data)NULL)

static pthread_mutex_t bql = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t work_cond = PTHREAD_COND_INITIALIZER;
static __thread CPUState *current_cpu;
static __thread CGLContextObj angle_current;
static EGLDisplay angle_display = (EGLDisplay)(uintptr_t)0x1234;

/* Track EGL single-thread exclusivity: a context may never be current on two threads at once. */
static pthread_mutex_t egl_lock = PTHREAD_MUTEX_INITIALIZER;
static EGLContext egl_active_ctx;
static pthread_t egl_active_owner;
static int make_current_calls;

static EGLBoolean eglMakeCurrent(EGLDisplay d, EGLSurface draw, EGLSurface read, EGLContext ctx)
{
    (void)draw;
    (void)read;
    assert(d == angle_display);
    pthread_mutex_lock(&egl_lock);
    make_current_calls++;
    if (ctx != EGL_NO_CONTEXT) {
        if (egl_active_ctx != EGL_NO_CONTEXT && !pthread_equal(egl_active_owner, pthread_self())) {
            pthread_mutex_unlock(&egl_lock);
            assert(!"EGL context made current while still current on another thread");
            return EGL_FALSE;
        }
        egl_active_ctx = ctx;
        egl_active_owner = pthread_self();
    } else {
        if (egl_active_ctx != EGL_NO_CONTEXT) {
            assert(pthread_equal(egl_active_owner, pthread_self()));
            egl_active_ctx = EGL_NO_CONTEXT;
        }
    }
    pthread_mutex_unlock(&egl_lock);
    return EGL_TRUE;
}

static int async_enqueues;
static int sync_enqueues;

static void async_run_on_cpu(CPUState *cpu, run_on_cpu_func func, run_on_cpu_data data)
{
    assert(cpu->queued_count < 4);
    cpu->queued_fn[cpu->queued_count] = func;
    cpu->queued_arg[cpu->queued_count] = data;
    cpu->queued_count++;
    async_enqueues++;
    pthread_cond_broadcast(&work_cond);
}

static void run_on_cpu(CPUState *cpu, run_on_cpu_func func, run_on_cpu_data data)
{
    assert(cpu->queued_count < 4);
    cpu->queued_fn[cpu->queued_count] = func;
    cpu->queued_arg[cpu->queued_count] = data;
    cpu->queued_count++;
    sync_enqueues++;
    pthread_cond_broadcast(&work_cond);
    while (cpu->queued_count > 0) {
        pthread_cond_wait(&work_cond, &bql);
    }
}

#include "handover.h"

static struct GLESAngleContext ctx_a = { (EGLContext)(uintptr_t)0xA1, (EGLSurface)(uintptr_t)0xA2 };
static struct GLESAngleContext ctx_b = { (EGLContext)(uintptr_t)0xB1, (EGLSurface)(uintptr_t)0xB2 };
static CPUState vcpu0 = { .id = 0 };
static CPUState vcpu1 = { .id = 1 };

static int stage;
static bool vcpu0_done;
static bool vcpu1_done;

static void drain_work(CPUState *cpu)
{
    while (cpu->queued_count > 0) {
        run_on_cpu_func fn = cpu->queued_fn[0];
        void *arg = cpu->queued_arg[0];
        memmove(&cpu->queued_fn[0], &cpu->queued_fn[1], (cpu->queued_count - 1) * sizeof(fn));
        memmove(&cpu->queued_arg[0], &cpu->queued_arg[1], (cpu->queued_count - 1) * sizeof(arg));
        cpu->queued_count--;
        fn(cpu, arg);
    }
    pthread_cond_broadcast(&work_cond);
}

static void *vcpu0_thread(void *unused)
{
    (void)unused;
    current_cpu = &vcpu0;
    pthread_mutex_lock(&bql);

    /* Step 1: vCPU 0 claims and makes ctx_a current; stays current across a second trap. */
    assert(gles_angle_claim());
    assert(CGLSetCurrentContext(&ctx_a) == 0);
    assert(angle_current == &ctx_a && angle_holder == &vcpu0);
    int mc_before = make_current_calls;
    assert(gles_angle_claim());
    assert(CGLSetCurrentContext(&ctx_a) == 0);
    assert(make_current_calls == mc_before);

    /* Signal vCPU 1 to attempt claim while vCPU 0 simulates start_exclusive waiting for vCPU 1 to exit. */
    vcpu0.exclusive_waiting = true;
    stage = 1;
    pthread_cond_broadcast(&work_cond);

    /* Wait until vCPU 1 has tried claiming (twice, deduplicated) and exited its loop (stage == 2). */
    while (stage < 2) {
        pthread_cond_wait(&work_cond, &bql);
    }
    vcpu0.exclusive_waiting = false;
    assert(async_enqueues == 1);

    /* vCPU 0 exits its exclusive work and runs queued work (gles_angle_let_go). */
    drain_work(&vcpu0);
    assert(angle_current == NULL && angle_holder == NULL && !angle_asked);

    stage = 3;
    pthread_cond_broadcast(&work_cond);

    /* Wait until vCPU 1 holds ctx_b (stage == 4), then test stale let_go on vCPU 0. */
    while (stage < 4) {
        pthread_cond_wait(&work_cond, &bql);
    }
    gles_angle_let_go(&vcpu0, RUN_ON_CPU_NULL);
    assert(angle_holder == &vcpu1);

    vcpu0_done = true;
    pthread_cond_broadcast(&work_cond);
    pthread_mutex_unlock(&bql);
    return NULL;
}

static void *vcpu1_thread(void *unused)
{
    (void)unused;
    current_cpu = &vcpu1;
    pthread_mutex_lock(&bql);

    while (stage < 1) {
        pthread_cond_wait(&work_cond, &bql);
    }

    /* vCPU 1 must not block while vCPU 0 holds the context: claim returns false and queues let_go once. */
    assert(!gles_angle_claim());
    assert(angle_asked && async_enqueues == 1);
    /* Retaking the trap before vCPU 0 lets go must not queue a duplicate work item. */
    assert(!gles_angle_claim());
    assert(async_enqueues == 1);

    /* vCPU 1 exits its loop, letting vCPU 0 finish exclusive work and run let_go. */
    stage = 2;
    pthread_cond_broadcast(&work_cond);

    while (stage < 3) {
        pthread_cond_wait(&work_cond, &bql);
    }

    /* Now vCPU 1 claims and makes ctx_b current. */
    assert(gles_angle_claim());
    assert(CGLSetCurrentContext(&ctx_b) == 0);
    assert(angle_current == &ctx_b && angle_holder == &vcpu1);

    stage = 4;
    pthread_cond_broadcast(&work_cond);

    /* Wait for main thread's run_on_cpu (snapshot/reset handover) and process it. */
    while (vcpu1.queued_count == 0) {
        pthread_cond_wait(&work_cond, &bql);
    }
    drain_work(&vcpu1);
    assert(angle_current == NULL && angle_holder == NULL);

    vcpu1_done = true;
    pthread_cond_broadcast(&work_cond);
    pthread_mutex_unlock(&bql);
    return NULL;
}

int main(void)
{
    alarm(10);

    /* 1. Verify Metal display open enables copyTextureToBufferForReadOptimization. */
    EGLDisplay d = gles_angle_open_display(fake_get_platform_display);
    assert(d != EGL_NO_DISPLAY);
#if defined(__APPLE__)
    assert(saw_metal_backend && saw_read_opt);
#endif

    /* 2. Verify vCPU-to-vCPU and main-thread context handover with real threads. */
    pthread_t t0, t1;
    assert(!pthread_create(&t0, NULL, vcpu0_thread, NULL));
    assert(!pthread_create(&t1, NULL, vcpu1_thread, NULL));

    pthread_mutex_lock(&bql);
    while (!vcpu0_done) {
        pthread_cond_wait(&work_cond, &bql);
    }
    /* Main thread (current_cpu == NULL) takes ctx_b for snapshot/reset while vCPU 1 holds it. */
    assert(current_cpu == NULL && angle_holder == &vcpu1);
    assert(CGLSetCurrentContext(&ctx_b) == 0);
    assert(sync_enqueues == 1 && angle_current == &ctx_b && angle_holder == NULL);
    assert(CGLSetCurrentContext(NULL) == 0);
    assert(angle_current == NULL && angle_holder == NULL);

    while (!vcpu1_done) {
        pthread_cond_wait(&work_cond, &bql);
    }
    pthread_mutex_unlock(&bql);

    pthread_join(t0, NULL);
    pthread_join(t1, NULL);
    puts("PASS: ANGLE Metal read opt, vCPU context retention, deadlock-free handover, main-thread drain");
    return 0;
}
