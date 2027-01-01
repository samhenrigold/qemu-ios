/* A recorded set of blocks comes over a network: whatever its counts and its length say, nothing outside it is read, and
 * one that is cut short, too large or not a set is refused whole. What its blocks can do is tests/ipod/tcg-sets-test.sh.
 *
 * SLICE accel/tcg/tb-trace.c range #define PAGE 4096 | /* A block that starts above
 * SLICE accel/tcg/tb-trace.c range typedef struct TBPage { | /* Blocks to translate when
 * SLICE accel/tcg/tb-trace.c range static uint32_t page_of( | static void init_tables(
 * SLICE accel/tcg/tb-trace.c fn add_set
 * PKG glib-2.0
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <glib.h>
#define MiB (1 << 20)
static uint32_t ldl_le_p(const void *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t ldq_le_p(const void *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static int refused;
#define error_report(...) (refused++)
static GHashTable *pages, *seen;
static uint32_t searched;
#include "slice.h"

/* Every byte of what was taken, as the translation reads it. */
static unsigned read_all(void)
{
    GHashTableIter i;
    gpointer value;
    unsigned sum = 0;

    g_hash_table_iter_init(&i, pages);
    while (g_hash_table_iter_next(&i, NULL, &value)) {
        unsigned same = 0;

        for (const TBPage *p = value; p; p = p->next, same++) {
            const uint8_t *block = p->data + PAGE_LEN;

            assert(blocks_of(p) <= PAGE && p->nstates <= 256);
            sum += page_of(p) + hash_of(p);
            for (uint32_t n = blocks_of(p); n--; block += BLOCK_LEN) {
                sum += block[0] + block[1];
                sum += block[2] < p->nstates ? p->states[block[2] * STATE_LEN + STATE_LEN - 1] : 0;
            }
        }
        assert(same <= SAME_MAX);
    }
    return sum;
}

/* In memory of its own, just as long, so that a read past it is caught. */
static bool taken(const uint8_t *set, size_t len, bool own)
{
    int before = refused;
    uint8_t *copy = malloc(len ? len : 1);

    memcpy(copy, set, len);
    add_set(copy, len, own, "test");
    read_all();
    return refused == before;
}

int main(void)
{
    static uint8_t good[16 + 2 * 12 + 3 * (16 + 3 * 5)], bad[sizeof(good)];
    static uint8_t large[SET_MAX + 1];
    static const uint32_t counts[] = { 0, 1, 255, 256, 257, 4096, 4097, 0x15555556, 0x55555555, 0x55555556, 0x7fffffff, 0x80000000, 0xfffffff0, 0xffffffff };
    uint32_t two = 2, three = 3, five = 5;

    pages = g_hash_table_new(g_int64_hash, g_int64_equal);
    seen = g_hash_table_new(g_int64_hash, g_int64_equal);
    memcpy(good, SET_MAGIC, 8);
    memcpy(good + 8, &two, 4);
    memcpy(good + 12, &three, 4);
    for (int i = 0; i < 3; i++) {
        uint8_t *page = good + 40 + i * 31;

        page[0] = page[4] = i;
        memcpy(page + 12, &five, 4);
        memset(page + 16, i, 15);
    }
    assert(taken(good, sizeof(good), true) && g_hash_table_size(pages) == 3);
    for (size_t n = 0; n < sizeof(good); n++) {
        assert(!taken(good, n, true));
    }
    for (size_t at = 8; at + 4 <= sizeof(good); at++) {     /* a count, or part of one, that lies */
        for (unsigned i = 0; i < sizeof(counts) / sizeof(*counts); i++) {
            memcpy(bad, good, sizeof(good));
            memcpy(bad + at, &counts[i], 4);
            taken(bad, sizeof(bad), i % 2);
        }
    }
    srand(1);
    for (int i = 0; i < 200000; i++) {
        memcpy(bad, good, sizeof(good));
        for (int k = rand() % 6; k >= 0; k--) {
            bad[8 + rand() % (sizeof(bad) - 8)] = rand();
        }
        taken(bad, rand() % (sizeof(bad) + 1), i % 2);
    }
    memcpy(large, good, 16);
    assert(!taken(large, sizeof(large), false));
    memset(large + 8, 0, 4);                                /* as many pages of one content as fit */
    three = (SET_MAX - 16) / 16;
    memcpy(large + 12, &three, 4);
    assert(taken(large, SET_MAX, false));
    return 0;
}
