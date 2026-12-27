/* An A-profile WFE waits for another core's SEV and no longer: one that came since the core's last WFE ends it at once
 * (the event register), one that comes while it waits wakes it, and with none it ends after wfe-ms. iOS 5's spin lock
 * waits so for the other core to let go; with a WFE that took no time it gave up after some 2 ms and panicked.
 *
 * Mutation (must fail this test): drop the broadcast from sev_wake, or the look at sevs before the wait.
 *
 * SLICE target/arm/tcg/op_helper.c range static struct { | void HELPER(yield)
 */
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/time.h>
#include <unistd.h>

typedef pthread_mutex_t QemuMutex;
typedef pthread_cond_t QemuCond;
typedef struct { uint32_t wfe_ms, wfe_seen; } ARMCPU;
typedef ARMCPU CPUARMState;
#define HELPER(name) helper_##name
#define env_archcpu(env) (env)
#define qemu_mutex_init(m) pthread_mutex_init(m, 0)
#define qemu_cond_init(c) pthread_cond_init(c, 0)
#define qemu_mutex_lock pthread_mutex_lock
#define qemu_mutex_unlock pthread_mutex_unlock
#define qemu_cond_broadcast pthread_cond_broadcast
#define qatomic_read(p) __atomic_load_n(p, __ATOMIC_SEQ_CST)
#define qatomic_inc(p) __atomic_fetch_add(p, 1, __ATOMIC_SEQ_CST)
#define smp_mb__after_rmw() __atomic_thread_fence(__ATOMIC_SEQ_CST)
#define qatomic_dec(p) __atomic_fetch_sub(p, 1, __ATOMIC_SEQ_CST)

static double now(void)
{
    struct timeval t;

    gettimeofday(&t, 0);
    return t.tv_sec * 1e3 + t.tv_usec / 1e3;
}

static void qemu_cond_timedwait(QemuCond *c, QemuMutex *m, int ms)
{
    double end = now() + ms;
    struct timespec t = {end / 1e3, (long)(end * 1e6) % 1000000000};

    pthread_cond_timedwait(c, m, &t);
}
#include "slice.h"

static double wfe(ARMCPU *cpu)
{
    double start = now();

    helper_wfe_wait(cpu);
    return now() - start;
}

static void *other(void *cpu)
{
    while (!qatomic_read(&wfe_event.waiting)) {
        usleep(100);
    }
    helper_sev_wake(cpu);
    return 0;
}

int main(void)
{
    ARMCPU a = {2000}, b = {2000}, off = {0};
    pthread_t t;

    helper_sev_wake(&b);
    assert(wfe(&a) < 1000);                     /* it came first */
    pthread_create(&t, 0, other, &b);
    assert(wfe(&a) < 1000);                     /* it comes while a waits */
    pthread_join(t, 0);
    a.wfe_ms = 30;
    assert(wfe(&a) >= 29);                      /* none comes */
    helper_sev_wake(&off);
    assert(wfe_event.sevs == 2 && wfe(&off) < 1000 && !wfe_event.waiting);
    puts("ok");
    return 0;
}
