/* Emscripten's event notifiers: a set one makes a poll return at once and only once cleared stops doing so, a set
 * between a poll's look and its wait is not slept through, and a poll with nothing set ends at its timeout.
 * SLICE util/event_notifier-wasm.c define NOTIFIER|FILES
 * SLICE util/event_notifier-wasm.c range static bool used[ | int event_notifier_init(
 * SLICE util/event_notifier-wasm.c range static __thread int64_t files_at | int qemu_poll_ns(
 * SLICE util/event_notifier-wasm.c fn event_notifier_init event_notifier_get_fd event_notifier_set
 * SLICE util/event_notifier-wasm.c fn event_notifier_test_and_clear qemu_poll_ns
 * CFLAGS -Wall -Wextra -Werror -Wno-unused-parameter
 * PKG glib-2.0
 */
#include <assert.h>
#include <errno.h>
#include <glib.h>
#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct EventNotifier { int rfd, wfd; bool initialized; } EventNotifier;
#define qatomic_xchg(p, v) __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST)
#define qatomic_set(p, v) __atomic_store_n(p, v, __ATOMIC_SEQ_CST)
#define qatomic_read(p) __atomic_load_n(p, __ATOMIC_SEQ_CST)
#define qatomic_load_acquire(p) __atomic_load_n(p, __ATOMIC_SEQ_CST)
#define qatomic_inc(p) ((void)__atomic_fetch_add(p, 1, __ATOMIC_SEQ_CST))
#define SCALE_MS 1000000
#define QEMU_CLOCK_REALTIME 0
static int64_t now_ns = 1;
static EventNotifier *set_before_wait;
static int waits;
int event_notifier_set(EventNotifier *e);

static int64_t qemu_clock_get_ns(int clock) { return now_ns; }
static void emscripten_futex_wake(void *p, int n) { }
static void emscripten_futex_wait(uint32_t *p, uint32_t seen, double ms)
{
    waits++;
    if (set_before_wait) {
        event_notifier_set(set_before_wait);
        set_before_wait = NULL;
    }
    if (*p == seen) {
        assert(ms > 0);
        now_ns += (int64_t)(ms * SCALE_MS) + 1;
    }
}
static int fake_poll(GPollFD *fds, guint n, int timeout)
{
    assert(timeout == 0);
    for (guint i = 0; i < n; i++) {
        fds[i].revents = 0;
    }
    return 0;
}
#define g_poll fake_poll
#include "slice.h"

int main(void)
{
    EventNotifier a, b;
    GPollFD fds[3] = { { .fd = 5, .events = G_IO_IN }, { .events = G_IO_IN }, { .events = G_IO_IN } };

    assert(!event_notifier_init(&a, 0) && !event_notifier_init(&b, 1));
    fds[1].fd = event_notifier_get_fd(&a);
    fds[2].fd = event_notifier_get_fd(&b);
    assert(fds[1].fd != fds[2].fd);

    assert(qemu_poll_ns(fds, 3, 0) == 1 && !fds[0].revents && !fds[1].revents && fds[2].revents == G_IO_IN);
    assert(event_notifier_test_and_clear(&b) && !event_notifier_test_and_clear(&b));

    int64_t t0 = now_ns;
    assert(qemu_poll_ns(fds, 3, 250 * SCALE_MS) == 0 && now_ns - t0 >= 250 * SCALE_MS && !fds[2].revents);

    set_before_wait = &a;
    waits = 0;
    assert(qemu_poll_ns(fds, 3, -1) == 1 && fds[1].revents == G_IO_IN && waits == 1);
    return 0;
}
