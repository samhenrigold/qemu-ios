/* A snapshot finds the textures of a guest that makes up their names, as GTA: Chinatown Wars does (5, 1993, 65535),
 * and still the bridge's own ones past the guest's range.
 *
 * SLICE hw/arm/gles-host.c define GLES_PRIVATE_NAME
 * SLICE hw/arm/gles-host.c range static GHashTable *gles_texture_names; | static void gles_texture_named(
 * SLICE hw/arm/gles-host.c fn gles_texture_named
 * SLICE hw/arm/gles-host-snapshot.c.inc define SNAP_SCAN_GAP
 * SLICE hw/arm/gles-host-snapshot.c.inc fn snap_scan_textures
 * PKG glib-2.0
 */
#include <assert.h>
#include <glib.h>
#include <stdbool.h>
#include <stdint.h>

typedef unsigned GLuint;
#include "slice.h"

int main(void)
{
    static const GLuint live[] = { 5, 1993, 65535, GLES_PRIVATE_NAME, GLES_PRIVATE_NAME + 2 };
    unsigned found = 0;

    gles_texture_named(5);
    gles_texture_named(1993);
    gles_texture_named(65535);
    gles_texture_named(3000);   /* deleted since */
    for (GLuint name = 1, gap = 0; snap_scan_textures(&name, &gap); name++) {
        bool is = false;
        for (unsigned i = 0; i < G_N_ELEMENTS(live); i++) is |= live[i] == name;
        if (!is) { gap++; continue; }
        gap = 0;
        assert(live[found++] == name);
    }
    assert(found == G_N_ELEMENTS(live));
    return 0;
}
