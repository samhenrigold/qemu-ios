/* Emscripten's clock never goes back, whatever the page's does and whichever thread asks.
 * SLICE util/qemu-timer-common.c fn get_clock
 * CFLAGS -Wall -Wextra -Werror
 */
#include <assert.h>
#include <stdint.h>

#define qatomic_read(p) __atomic_load_n(p, __ATOMIC_RELAXED)
static double page_ms;
static int64_t other_thread;
static int64_t qatomic_cmpxchg(int64_t *p, int64_t old, int64_t new)
{
    if (other_thread) {
        *p = other_thread;
        other_thread = 0;
    }
    __atomic_compare_exchange_n(p, &old, new, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return old;
}
#define SCALE_MS 1000000
static double clock_ms(void) { return page_ms; }
#include "slice.h"

int main(void)
{
    page_ms = 100;
    assert(get_clock() == 100 * SCALE_MS);
    page_ms = 99.5;
    assert(get_clock() == 100 * SCALE_MS);
    page_ms = 101;
    other_thread = 102 * SCALE_MS;
    assert(get_clock() == 102 * SCALE_MS);
    page_ms = 103;
    assert(get_clock() == 103 * SCALE_MS);
    return 0;
}
