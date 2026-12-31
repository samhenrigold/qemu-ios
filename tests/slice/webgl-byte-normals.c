/* The browser's GL bridge scales a normal's bytes and shorts as Apple's GL and ANGLE do, so that Cube Runner's ground,
 * whose normals are the bytes (0, 1, 0), still points straight up once normalized.
 *
 * SLICE hw/arm/gles-host-webgl.c define DRAW_UNITS
 * SLICE hw/arm/gles-host-webgl.c range typedef struct { GLfloat pos[4], color[4] | \n
 * SLICE hw/arm/gles-host-webgl.c range typedef struct { const uint8_t *p; GLint size, stride; | \n
 * SLICE hw/arm/gles-host-webgl.c fn fill
 * PKG glib-2.0
 */
#include <assert.h>
#include <glib.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

typedef float GLfloat;
typedef int GLint;
typedef unsigned GLenum;
enum { GL_BYTE = 0x1400, GL_UNSIGNED_BYTE, GL_SHORT, GL_FLOAT = 0x1406 };
#include "slice.h"

int main(void)
{
    static const int8_t bytes[] = { 0, 1, 0, 127, -127, -128 };
    static const int16_t shorts[] = { 0, 1, 32767 };
    static const GLfloat none[4];
    Vertex v[2];

    fill(&(Array){ (const uint8_t *)bytes, 3, 3, GL_BYTE, true }, none, true, v->normal, 3, 2);
    assert(v[0].normal[0] == 0 && v[0].normal[1] > 0 && v[0].normal[2] == 0);
    assert(v[1].normal[0] == 1 && v[1].normal[1] == -1 && v[1].normal[2] == -1);
    fill(&(Array){ (const uint8_t *)shorts, 3, 6, GL_SHORT, true }, none, true, v->normal, 3, 1);
    assert(v[0].normal[0] == 0 && v[0].normal[1] > 0 && v[0].normal[2] == 1);
    fill(&(Array){ (const uint8_t *)bytes, 3, 3, GL_BYTE, true }, none, false, v->pos, 4, 1);
    assert(v[0].pos[1] == 1 && v[0].pos[3] == 1);
    return 0;
}
