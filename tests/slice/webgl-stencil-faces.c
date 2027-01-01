/* Front and back faces keep a stencil state each, as ES 2.0 has them, and both reach WebGL: a shadow volume counts up on
 * one and down on the other in one draw.
 * SLICE hw/arm/gles-host-webgl.c range typedef struct { GLenum func, op[3] | /* Which shader
 * SLICE:state hw/arm/gles-host-webgl.c fn compare_ok
 * SLICE:state hw/arm/gles-host-webgl.c range static bool has_face( | void es1_glBlendFuncSeparate(
 * SLICE:state hw/arm/gles-host-webgl.c fn set_raster
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <OpenGL/gl3.h>
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#include "slice.h"
static struct { Raster raster; } own, *es = &own;
static struct { Raster now; } gl;
static GLenum sent[2][3], error;
static void fail(GLenum e) { error = e; }
#define glEnable(c)
#define glDisable(c)
#define glDepthMask(a)
#define glColorMask(a, b, c, d)
#define glViewport(a, b, c, d)
#define glScissor(a, b, c, d)
#define glDepthRangef(a, b)
#define glPolygonOffset(a, b)
#define glBlendFuncSeparate(a, b, c, d)
#define glBlendColor(a, b, c, d)
#define glBlendEquationSeparate(a, b)
#define glDepthFunc(a)
#define glCullFace(a)
#define glFrontFace(a)
#define glStencilFuncSeparate(f, a, b, c)
#define glStencilMaskSeparate(f, a)
#define glStencilOpSeparate(f, a, b, c) memcpy(sent[(f) == GL_BACK], (GLenum[]){ a, b, c }, 12)
#include "state.h"

int main(void)
{
    stencil_op(GL_FRONT, GL_KEEP, GL_KEEP, GL_INCR);
    stencil_op(GL_BACK, GL_KEEP, GL_KEEP, GL_DECR);
    set_raster(&es->raster);
    assert(sent[0][2] == GL_INCR && sent[1][2] == GL_DECR);
    es1_glStencilOp(GL_ZERO, GL_ZERO, GL_INVERT);
    set_raster(&es->raster);
    assert(sent[0][2] == GL_INVERT && sent[1][2] == GL_INVERT && !error);
    stencil_mask(GL_ALWAYS, 1);
    assert(error == GL_INVALID_ENUM);
    return 0;
}
