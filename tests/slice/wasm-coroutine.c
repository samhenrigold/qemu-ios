/* Emscripten's coroutines run on their caller's stack: entering one runs it to its end and gives the caller its
 * identity back, one entered from another nests, and one that yields aborts rather than go on without having waited.
 * SLICE util/coroutine-wasm.c range static __thread Coroutine leader; | Coroutine *qemu_coroutine_new(
 * SLICE util/coroutine-wasm.c fn qemu_coroutine_new qemu_coroutine_delete qemu_coroutine_switch
 * SLICE util/coroutine-wasm.c fn qemu_coroutine_self qemu_in_coroutine
 * CFLAGS -Wall -Wextra -Werror -Wno-unused-parameter
 * PKG glib-2.0
 */
#include <assert.h>
#include <glib.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

typedef enum { COROUTINE_YIELD = 1, COROUTINE_TERMINATE = 2, COROUTINE_ENTER = 3 } CoroutineAction;
typedef struct Coroutine Coroutine;
struct Coroutine { void (*entry)(void *); void *entry_arg; Coroutine *caller; };
#include "slice.h"

static char order[8];
static int at;

static CoroutineAction enter(void (*entry)(void *), void *arg)
{
    Coroutine *co = qemu_coroutine_new(), *from = qemu_coroutine_self();
    co->entry = entry;
    co->entry_arg = arg;
    co->caller = from;
    CoroutineAction ret = qemu_coroutine_switch(from, co, COROUTINE_ENTER);
    assert(qemu_coroutine_self() == from);
    qemu_coroutine_delete(co);
    return ret;
}

static void inner(void *arg)
{
    assert(qemu_in_coroutine() && qemu_coroutine_self()->caller == arg);
    order[at++] = 'i';
}

static void outer(void *arg)
{
    order[at++] = 'o';
    assert(enter(inner, qemu_coroutine_self()) == COROUTINE_TERMINATE);
    assert(qemu_in_coroutine());
    order[at++] = 'O';
}

static void yields(void *arg)
{
    Coroutine *self = qemu_coroutine_self();
    qemu_coroutine_switch(self, self->caller, COROUTINE_YIELD);
    _exit(0);
}

int main(void)
{
    int status;

    assert(!qemu_in_coroutine());
    assert(enter(outer, NULL) == COROUTINE_TERMINATE);
    assert(!qemu_in_coroutine() && g_str_equal(order, "oiO"));

    if (!fork()) {
        enter(yields, NULL);
        _exit(0);
    }
    wait(&status);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
    return 0;
}
