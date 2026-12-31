/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Event notifiers for Emscripten, without pipes: every read, write or poll of
 * a pipe there is a call to the page's main thread that the caller waits for,
 * and a vCPU sets a notifier each time the guest arms a timer. A notifier is a
 * flag, its descriptor a number no file has, and a poll waits on a futex.
 */

#include "qemu/osdep.h"
#include "qemu/event_notifier.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include <emscripten/threading.h>

#define NOTIFIERS_MAX 1024
#define NOTIFIER_FD_BASE (1 << 20)

static bool used[NOTIFIERS_MAX];
static bool pending[NOTIFIERS_MAX];
static uint32_t sets; /* counts them, for polls to wait on */

int event_notifier_init(EventNotifier *e, int active)
{
    for (int i = 0; i < NOTIFIERS_MAX; i++) {
        if (!qatomic_xchg(&used[i], true)) {
            e->rfd = e->wfd = NOTIFIER_FD_BASE + i;
            e->initialized = true;
            qatomic_set(&pending[i], active);
            return 0;
        }
    }
    return -EMFILE;
}

void event_notifier_cleanup(EventNotifier *e)
{
    if (e->initialized) {
        qatomic_set(&used[e->rfd - NOTIFIER_FD_BASE], false);
        e->rfd = e->wfd = -1;
        e->initialized = false;
    }
}

int event_notifier_get_fd(const EventNotifier *e)
{
    return e->rfd;
}

int event_notifier_get_wfd(const EventNotifier *e)
{
    return e->wfd;
}

int event_notifier_set(EventNotifier *e)
{
    if (!e->initialized) {
        return -1;
    }
    if (!qatomic_xchg(&pending[e->wfd - NOTIFIER_FD_BASE], true)) {
        qatomic_inc(&sets);
        emscripten_futex_wake(&sets, INT_MAX);
    }
    return 0;
}

int event_notifier_test_and_clear(EventNotifier *e)
{
    return e->initialized &&
           qatomic_xchg(&pending[e->rfd - NOTIFIER_FD_BASE], false);
}

/*
 * shortcut: a thread looks at files only this often (they are glib's own
 * wakeup pipe and the signal pipe, neither used in a page); wait for them
 * through Emscripten's poll if a socket is ever polled.
 */
#define FILES_POLL_MS 100
static __thread int64_t files_at;

int qemu_poll_ns(GPollFD *fds, guint nfds, int64_t timeout)
{
    int64_t end = timeout < 0 ? INT64_MAX
                  : qemu_clock_get_ns(QEMU_CLOCK_REALTIME) + timeout;
    g_autofree GPollFD *files = g_new(GPollFD, nfds);
    g_autofree guint *file_index = g_new(guint, nfds);
    guint nfiles = 0;

    for (guint i = 0; i < nfds; i++) {
        if (fds[i].fd < NOTIFIER_FD_BASE) {
            file_index[nfiles] = i;
            files[nfiles++] = fds[i];
        }
    }
    while (true) {
        uint32_t seen = qatomic_load_acquire(&sets);
        int64_t now, until;
        int ready = 0;

        for (guint i = 0; i < nfds; i++) {
            if (fds[i].fd >= NOTIFIER_FD_BASE) {
                fds[i].revents = qatomic_read(&pending[fds[i].fd - NOTIFIER_FD_BASE])
                                 ? fds[i].events & G_IO_IN : 0;
                ready += fds[i].revents != 0;
            }
        }
        now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
        if (nfiles && now >= files_at) {
            ready += MAX(g_poll(files, nfiles, 0), 0);
            files_at = now + FILES_POLL_MS * SCALE_MS;
        }
        if (ready || now >= end) {
            for (guint i = 0; i < nfiles; i++) {
                fds[file_index[i]].revents = files[i].revents;
            }
            return ready;
        }
        until = nfiles ? MIN(end, files_at) : end;
        emscripten_futex_wait(&sets, seen, until == INT64_MAX ? INFINITY
                              : (until - now) / (double)SCALE_MS);
    }
}
