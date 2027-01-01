/* A texture's level has a key of its own in the tables that a saved state is made from. The host's own names start at
 * 0x40000000, which four bits further up no longer fits 32 bits: deleting such a texture forgot the guest's of the same
 * number, and a saved Angry Birds came back with its score as white boxes.
 *
 * SLICE hw/arm/gles-host.c define GLES_PRIVATE_NAME
 * SLICE hw/arm/gles-host.c fn gles_level_key
 * PKG glib-2.0
 */
#include <assert.h>
#include <glib.h>
#include <stdint.h>
#include "slice.h"

int main(void)
{
    GHashTable *keys = g_hash_table_new(NULL, NULL);

    for (uint32_t name = 1; name < 70000; name++) {
        for (unsigned level = 0; level < 13; level++) {
            assert(g_hash_table_add(keys, gles_level_key(name, level)));
            assert(g_hash_table_add(keys, gles_level_key(GLES_PRIVATE_NAME + name, level)));
        }
    }
    g_hash_table_destroy(keys);
    return 0;
}
