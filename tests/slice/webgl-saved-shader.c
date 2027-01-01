/* A shader of a state saved on a Mac, back as GLSL ES for a browser: gles_es2_glsl made it GLSL 1.20, which WebGL refuses, and
 * iOS 5's interface was not drawn.
 *
 * SLICE hw/arm/gles-host.c fn gles_es2_glsl
 * SLICE hw/arm/gles-host-webgl-es2.c.inc fn glsl_saved
 * PKG glib-2.0
 */
#include <assert.h>
#include <glib.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#define strchrnul(s, c) (strchr(s, c) ?: (s) + strlen(s))
#include "slice.h"

int main(void)
{
    static const char guest[] =
        "#extension GL_OES_standard_derivatives : enable\n"
        "precision mediump float;\nvarying lowp vec4 color;\nuniform sampler2D image;\n"
        "#if GL_ES\nvoid main() { gl_FragColor = color * texture2D(image, vec2(0.5)); }\n#endif\n";
    g_autofree char *mac = gles_es2_glsl(guest);
    g_autofree char *fragment = glsl_saved(mac, true), *vertex = glsl_saved(mac, false), *own = glsl_saved(guest, true);
    const char *precision = strstr(fragment, "precision highp float;");

    assert(g_str_has_prefix(mac, "#version 120\n") && strstr(mac, "#define lowp\n") && !strstr(mac, "precision"));
    assert(!strstr(fragment, "#version") && !strstr(fragment, "#define lowp") && !strstr(fragment, "#define highp"));
    assert(precision && precision < strstr(fragment, "varying"));
    assert(strstr(fragment, "varying lowp vec4 color;") && strstr(fragment, "#define ES_GL_ES 1\n"));
    assert(!strstr(vertex, "precision"));
    assert(!strcmp(own, guest));

    /* an extension has to come before any statement */
    g_autofree char *late = glsl_saved("#version 120\n#define lowp\n#extension GL_X : enable\nvarying lowp float a;\n", true);
    assert(strstr(late, "#extension") < strstr(late, "precision"));
    puts("PASS: a shader saved as desktop GLSL is GLSL ES again, with its qualifiers and a precision");
    return 0;
}
