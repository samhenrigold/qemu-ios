/* Vertex arrays based at address zero: GTA: Chinatown Wars calls glVertexPointer(3, GL_SHORT, 16, 0) and draws from
 * first = address / 16, and its whole city was refused as a null array. An array that really starts in the guest's
 * first page still is one.
 *
 * SLICE:gles-prelude hw/arm/gles-host.c range /* TargetConditionals.h is Apple-only | /* Old guest engines retain
 * SLICE:gles-refusals hw/arm/gles-host.c range /* ---------------------------------------------------------------- refusals | /* Only expose formats our decoder accepts
 * SLICE hw/arm/gles-host.c define GLES_FIXED
 * SLICE hw/arm/gles-host.c fn gles_type_size gles_array_name gles_array_null gles_array_bytes
 * CFLAGS -I$ROOT/include -Wno-pointer-to-int-cast -Wno-pointer-bool-conversion -framework OpenGL -framework VideoToolbox -framework CoreVideo -framework CoreMedia -framework CoreFoundation
 * PKG glib-2.0
 */
#include "ipod-gles.h"
static int gles_strict;
static uint64_t gles_t(void) { return 0; }
static uint8_t vertices[0x40] = { 7 };
int gles_guest_rw(CPUState *cpu, vaddr addr, void *data, size_t n, bool write)
{
    if (addr < 0x4000 || addr - 0x4000 + n > sizeof(vertices)) return -1;
    memcpy(data, vertices + (addr - 0x4000), n);
    return 0;
}
#include "slice.h"

int main(void)
{
    GLESArray a = { .enabled = true, .size = 3, .type = GL_SHORT, .stride = 16, .client_state = GL_VERTEX_ARRAY };
    uint32_t stride = 0;
    const uint8_t *p = gles_array_bytes(NULL, &a, 0x4000 / 16, 4, &stride);

    assert(p && p[0] == 7 && stride == 16);
    assert(!gles_array_bytes(NULL, &a, 0, 4, &stride));
    assert(!gles_array_bytes(NULL, &a, 100, 4, &stride));
    return 0;
}
