/* EXT_debug_label (877-878) and EXT_debug_marker (879-881) no-op dispatch.
 *
 * iOS 10 system frameworks and Unity/GLKit apps call these entry points
 * unconditionally without checking GL_EXTENSIONS. Verify they are accepted
 * without raising GL errors or refusals, and that glGetObjectLabelEXT writes
 * *length = 0 and label[0] = '\0' when non-null and bufSize > 0.
 *
 * SLICE:gles-prelude hw/arm/gles-host.c range /* TargetConditionals.h is Apple-only | /* Old guest engines retain
 * SLICE:gles-refusals hw/arm/gles-host.c range /* ---------------------------------------------------------------- refusals | /* Only expose formats our decoder accepts
 * SLICE hw/arm/gles-host.c fn gles_reject gles_es2_write gles_debug_marker_call
 * CFLAGS -I$ROOT/include -Wno-pointer-to-int-cast -Wno-pointer-bool-conversion -framework OpenGL -framework VideoToolbox -framework CoreVideo -framework CoreMedia -framework CoreFoundation
 * PKG glib-2.0
 */
#include "ipod-gles.h"
#include "slice.h"

static uint8_t guest_mem[256];

int gles_guest_rw(CPUState *cpu, vaddr addr, void *p, size_t n, bool w)
{
    (void)cpu;
    if (addr > sizeof(guest_mem) || n > sizeof(guest_mem) - addr) {
        return -1;
    }
    if (w) {
        memcpy(guest_mem + addr, p, n);
    } else {
        memcpy(p, guest_mem + addr, n);
    }
    return 0;
}

int main(void)
{
    int64_t r = -1;
    uint32_t a[5] = {0};

    /* 877 glLabelObjectEXT: no-op */
    a[0] = GL_TEXTURE; a[1] = 1; a[2] = 4; a[3] = 0x10;
    assert(gles_debug_marker_call(NULL, 877, 4, a, &r));
    assert(r == 0 && gh.error == GL_NO_ERROR);

    /* 879 glInsertEventMarkerEXT: no-op */
    a[0] = 4; a[1] = 0x10;
    assert(gles_debug_marker_call(NULL, 879, 2, a, &r));
    assert(r == 0 && gh.error == GL_NO_ERROR);

    /* 880 glPushGroupMarkerEXT: no-op */
    assert(gles_debug_marker_call(NULL, 880, 2, a, &r));
    assert(r == 0 && gh.error == GL_NO_ERROR);

    /* 881 glPopGroupMarkerEXT: no-op */
    assert(gles_debug_marker_call(NULL, 881, 0, a, &r));
    assert(r == 0 && gh.error == GL_NO_ERROR);

    /* 878 glGetObjectLabelEXT: writes *length = 0 and label[0] = '\0' */
    memset(guest_mem, 0xAA, sizeof(guest_mem));
    a[0] = GL_TEXTURE; a[1] = 1; a[2] = 32; a[3] = 0x20; a[4] = 0x40;
    assert(gles_debug_marker_call(NULL, 878, 5, a, &r));
    assert(r == 0 && gh.error == GL_NO_ERROR);
    GLsizei len = -1;
    memcpy(&len, guest_mem + 0x20, sizeof(len));
    assert(len == 0);
    assert(guest_mem[0x40] == '\0');
    assert(guest_mem[0x41] == 0xAA);

    /* 878 with bufSize == 0: writes *length = 0, does not touch label */
    memset(guest_mem, 0xBB, sizeof(guest_mem));
    a[2] = 0; a[3] = 0x20; a[4] = 0x40;
    assert(gles_debug_marker_call(NULL, 878, 5, a, &r));
    assert(r == 0 && gh.error == GL_NO_ERROR);
    memcpy(&len, guest_mem + 0x20, sizeof(len));
    assert(len == 0);
    assert(guest_mem[0x40] == 0xBB);

    /* 878 with NULL pointers: succeeds without faulting */
    a[2] = 16; a[3] = 0; a[4] = 0;
    assert(gles_debug_marker_call(NULL, 878, 5, a, &r));
    assert(r == 0 && gh.error == GL_NO_ERROR);

    /* 878 with negative bufSize: GL_INVALID_VALUE and memory untouched */
    memset(guest_mem, 0xCC, sizeof(guest_mem));
    a[2] = (uint32_t)-1; a[3] = 0x20; a[4] = 0x40;
    assert(gles_debug_marker_call(NULL, 878, 5, a, &r));
    assert(gh.error == GL_INVALID_VALUE);
    assert(guest_mem[0x20] == 0xCC && guest_mem[0x40] == 0xCC);
    gh.error = GL_NO_ERROR;

    /* 878 with truncated argc: GL_INVALID_VALUE */
    assert(gles_debug_marker_call(NULL, 878, 3, a, &r));
    assert(gh.error == GL_INVALID_VALUE);
    gh.error = GL_NO_ERROR;

    /* Non-debug-marker slots are not claimed */
    assert(!gles_debug_marker_call(NULL, 882, 3, a, &r));
    assert(!gles_debug_marker_call(NULL, 876, 3, a, &r));

    puts("debug markers PASS");
    return 0;
}
