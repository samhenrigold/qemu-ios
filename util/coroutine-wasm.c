/*
 * Coroutines for Emscripten, on their caller's stack
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * Giving a coroutine a stack of its own takes Asyncify, which instruments every
 * function that can be on the stack at a switch. Entering one here calls it, so
 * it has to end before that returns. Those of a page do: files are in memory or
 * read synchronously (thread_pool_submit_co), an incoming state is loaded
 * outside a coroutine, and there is no QMP monitor.
 *
 * shortcut: a coroutine that yields aborts; give it a thread of its own when a
 * page needs one (QMP, a block job).
 */

#include "qemu/osdep.h"
#include "qemu/coroutine_int.h"

static __thread Coroutine leader;
static __thread Coroutine *current;

Coroutine *qemu_coroutine_new(void)
{
    return g_new0(Coroutine, 1);
}

void qemu_coroutine_delete(Coroutine *co)
{
    g_free(co);
}

CoroutineAction qemu_coroutine_switch(Coroutine *from, Coroutine *to,
                                      CoroutineAction action)
{
    if (action != COROUTINE_ENTER) {
        fprintf(stderr, "A coroutine yields, which this build cannot do "
                "(util/coroutine-wasm.c); the stack says which\n");
        abort();
    }
    current = to;
    to->entry(to->entry_arg);
    current = from;
    return COROUTINE_TERMINATE;
}

Coroutine *qemu_coroutine_self(void)
{
    if (!current) {
        current = &leader;
    }
    return current;
}

bool qemu_in_coroutine(void)
{
    return current && current->caller;
}
