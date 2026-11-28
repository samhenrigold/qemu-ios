/* A buffer object comes into being at a bind of any name (ES 1.1 needs no glGenBuffers), so its GLESBuffer and table
 * slot are charged to GLES_MAX_GPU_BYTES like its data, and given back when it goes: a guest binding name after name
 * grew the host by one object each, without bound. Past the cap the bind leaves no buffer bound, as an object GL
 * couldn't make.
 *
 * SLICE:gles-prelude hw/arm/gles-host.c range /* TargetConditionals.h is Apple-only | /* Old guest engines retain
 * SLICE:gles-refusals hw/arm/gles-host.c range /* ---------------------------------------------------------------- refusals | /* Only expose formats our decoder accepts
 * SLICE hw/arm/gles-host.c define GLES_MAX_BUFFER_BYTES|GLES_BUFFER_OBJECT_BYTES
 * SLICE hw/arm/gles-host.c fn gles_buffer_destroy gles_buffer_intern
 * CFLAGS -I$ROOT/include -Wno-pointer-to-int-cast -Wno-pointer-bool-conversion -framework OpenGL -framework VideoToolbox -framework CoreVideo -framework CoreMedia -framework CoreFoundation
 * PKG glib-2.0
 */
#include "ipod-gles.h"
int gles_guest_rw(CPUState *cpu, vaddr addr, void *p, size_t n, bool write) { return -1; }
#include "slice.h"

int main(void)
{
    /* Room for ten objects. */
    gles_held_bytes = GLES_MAX_GPU_BYTES - 10 * GLES_BUFFER_OBJECT_BYTES;
    for (uint32_t name = 1; name <= 10; name++) assert(gles_buffer_intern(name));
    assert(gles_buffer_bytes == 10 * GLES_BUFFER_OBJECT_BYTES);
    assert(gles_buffer_intern(5));              /* one the guest has: no new object */
    assert(!gles_buffer_intern(11) && g_hash_table_size(gh.buffers) == 10);
    /* Deleting one makes room for another. */
    g_hash_table_remove(gh.buffers, GUINT_TO_POINTER(3));
    assert(gles_buffer_bytes == 9 * GLES_BUFFER_OBJECT_BYTES && gles_buffer_intern(11));
    g_hash_table_destroy(gh.buffers);
    assert(gles_buffer_bytes == 0);
    return 0;
}
