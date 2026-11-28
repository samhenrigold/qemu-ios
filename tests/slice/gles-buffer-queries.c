/* glIsBuffer (645) and glGetBufferPointerv (652) dispatch against gh.buffers.
 *
 * SLICE hw/arm/gles-host.c range case GLES_ID_glIsBuffer: | case GLES_SLOT_GET_RB_PARAMETERIV:
 * PKG glib-2.0
 */
#include <assert.h>
#include <glib.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define GL_INVALID_ENUM 0x0500
#define GL_INVALID_OPERATION 0x0502
#define GLES_ID_glIsBuffer 645
#define GLES_ID_glGetBufferPointerv 652

typedef struct { int unused; } CPUState;
typedef struct { uint32_t map_va; } GLESBuffer;

static struct { GHashTable *buffers; } gh;
static GLESBuffer *bound_buf;
static uint32_t written_va;
static int64_t rejected;

static GLESBuffer *gles_buffer_bound(uint32_t target)
{
    return target == 0x8892 ? bound_buf : NULL;
}

static int64_t gles_reject(unsigned e)
{
    rejected = e;
    return -1;
}

static int gles_guest_rw(CPUState *cpu, uint32_t va, void *buf, size_t len, int write)
{
    (void)cpu; (void)va;
    assert(write && len == sizeof(uint32_t));
    memcpy(&written_va, buf, sizeof(written_va));
    return 0;
}

static int64_t dispatch(uint32_t slot, const uint32_t *a)
{
    CPUState state, *cpu = &state;
    written_va = 0;
    rejected = 0;
    switch (slot) {
#include "slice.h"
        return -2;
    }
    return -2;
}

int main(void)
{
    gh.buffers = g_hash_table_new(g_direct_hash, g_direct_equal);
    GLESBuffer buf = { .map_va = 0x20004000 };
    g_hash_table_insert(gh.buffers, GUINT_TO_POINTER(7), &buf);

    uint32_t a[3] = {7, 0, 0};
    assert(dispatch(GLES_ID_glIsBuffer, a) == 1);
    a[0] = 99;
    assert(dispatch(GLES_ID_glIsBuffer, a) == 0);
    a[0] = 0;
    assert(dispatch(GLES_ID_glIsBuffer, a) == 0);

    /* glGetBufferPointerv: unbound -> GL_INVALID_OPERATION */
    bound_buf = NULL;
    a[0] = 0x8892; a[1] = 0x88BD; a[2] = 0x1000;
    assert(dispatch(GLES_ID_glGetBufferPointerv, a) == -1 && rejected == GL_INVALID_OPERATION);

    /* glGetBufferPointerv: bound, bad pname -> GL_INVALID_ENUM */
    bound_buf = &buf;
    a[1] = 0x1234;
    assert(dispatch(GLES_ID_glGetBufferPointerv, a) == -1 && rejected == GL_INVALID_ENUM);

    /* glGetBufferPointerv: bound, GL_BUFFER_MAP_POINTER_OES -> writes map_va */
    a[1] = 0x88BD;
    assert(dispatch(GLES_ID_glGetBufferPointerv, a) == 0 && written_va == 0x20004000);

    g_hash_table_destroy(gh.buffers);
    puts("buffer queries PASS");
    return 0;
}
