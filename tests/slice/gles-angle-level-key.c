/* 64-bit texture-level hash keys (gles_level_key) must never collide across private (0x40000000+) and arbitrary
 * 32-bit guest texture names. A 32-bit packed key collided names like 0x0f000001 with 0x40000001, 0x10000001 with
 * 0x00000001, and 0x80000001 with 0x40000001, breaking ANGLE framebuffer fetch and snapshot texture metadata.
 *
 * SLICE hw/arm/gles-host.c fn gles_level_key
 * PKG glib-2.0
 */
#include <assert.h>
#include <glib.h>
#include <stdint.h>
#include <stdio.h>

#include "slice.h"

int main(void)
{
    _Static_assert(UINTPTR_MAX > UINT32_MAX, "host tests run on 64-bit pointers");

    const uint32_t names[] = {
        1u,
        0x00000042u,
        0x0f000001u,    /* collided with 0x40000001 under 32-bit high-range packing */
        0x10000001u,    /* collided with 1u under 32-bit << 4 truncation */
        0x20000001u,    /* collided with 1u under 32-bit << 4 truncation */
        0x40000000u,    /* GLES_PRIVATE_NAME */
        0x40000001u,    /* first private texture (drawable / feedback) */
        0x41000001u,    /* collided with 1u under 32-bit (name & 0x3fffffff) + 0x0f000000 << 4 */
        0x80000001u,    /* collided with 0x40000001 under 32-bit name >> 30 packing */
        0xc0000001u,    /* collided with 0x40000001 under 32-bit name >> 30 packing */
        0xffffffffu,
    };
    const unsigned n_names = sizeof(names) / sizeof(names[0]);
    const unsigned n_levels = 13;

    GHashTable *meta = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);

    /* Every (name, level) pair must map to a unique key. */
    for (unsigned i = 0; i < n_names; i++) {
        for (unsigned lvl = 0; lvl < n_levels; lvl++) {
            gpointer k = gles_level_key(names[i], lvl);
            assert(!g_hash_table_contains(meta, k));
            uint64_t *val = g_new(uint64_t, 1);
            *val = ((uint64_t)names[i] << 8) | lvl;
            g_hash_table_insert(meta, k, val);
        }
    }
    assert(g_hash_table_size(meta) == n_names * n_levels);

    /* Deleting private names must leave all guest names (including 1u, 0x0f000001u, 0x10000001u, 0x80000001u) intact. */
    for (unsigned lvl = 0; lvl < n_levels; lvl++) {
        assert(g_hash_table_remove(meta, gles_level_key(0x40000000u, lvl)));
        assert(g_hash_table_remove(meta, gles_level_key(0x40000001u, lvl)));
        assert(g_hash_table_remove(meta, gles_level_key(0x41000001u, lvl)));
    }
    for (unsigned i = 0; i < n_names; i++) {
        if (names[i] == 0x40000000u || names[i] == 0x40000001u || names[i] == 0x41000001u) {
            continue;
        }
        for (unsigned lvl = 0; lvl < n_levels; lvl++) {
            uint64_t *val = g_hash_table_lookup(meta, gles_level_key(names[i], lvl));
            assert(val != NULL && *val == (((uint64_t)names[i] << 8) | lvl));
        }
    }

    g_hash_table_destroy(meta);
    puts("PASS: 64-bit gles_level_key has zero collisions across guest and private 32-bit texture names");
    return 0;
}
