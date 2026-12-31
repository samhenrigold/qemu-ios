/* A depth buffer of a state saved on the Mac is one in the browser too, whichever depth the Mac's GL gave the guest:
 * without it the drawable is incomplete, and Asphalt 5 stayed black.
 * SLICE hw/arm/gles-host-webgl.c fn depth_format
 */
#include <assert.h>
#include <stdbool.h>
typedef unsigned GLenum;
enum { GL_DEPTH_COMPONENT = 0x1902, GL_DEPTH_COMPONENT16_OES = 0x81A5, GL_DEPTH_COMPONENT24_OES = 0x81A6 };
#include "slice.h"

int main(void)
{
    assert(depth_format(0x81A5) && depth_format(0x81A6) && depth_format(0x81A7));
    assert(!depth_format(0x8058));
    return 0;
}
