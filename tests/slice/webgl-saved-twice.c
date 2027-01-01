/* A program of a state that was saved in the page, restored and saved again still links, with its uniforms and attributes.
 * Apps delete their shaders right after a link, and so does the restore; the bridge then forgot their sources, where GL keeps
 * them as long as a program has them. The next restore had nothing to link, and the picture froze (5.1.1, kept iPods).
 * And the program in use is the same one after a restore, which gives it another name.
 *
 * SLICE hw/arm/gles-host-snapshot.c.inc range typedef struct { GByteArray *b; FILE *out; } SnapW; | /* ---- per-context GL state
 * SLICE hw/arm/gles-host.c fn gles_glsl_table gles_glsl_host gles_uloc_table gles_uloc_map gles_uloc_guest
 * SLICE:es2 hw/arm/gles-host-webgl-es2.c.inc range typedef struct { char *name; GLenum type; GLint size, at; | void es2_glVertexAttrib4fv(
 * SLICE:es2 hw/arm/gles-host-webgl-es2.c.inc fn variable_add
 * SLICE:snap hw/arm/gles-host.c fn gles_es2_fetch_use
 * SLICE:snap hw/arm/gles-host-snapshot.c.inc fn snap_put_glsl snap_set_uniform
 * SLICE:snap hw/arm/gles-host-snapshot.c.inc range typedef struct { char *name; GLenum type; GLint at; bool valued; | /* All objects of the namespace current
 * SLICE:current hw/arm/gles-host-snapshot.c.inc range         if (objects) snap_get_objects(&r); |         snap_restore_queries(h);
 * PKG glib-2.0
 * CFLAGS -DGL_SILENCE_DEPRECATION
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <glib.h>
#include <OpenGL/gl3.h>

typedef struct { GHashTable *glsl, *uloc; uint32_t glsl_next; } GLESGroup;
static struct { GLESGroup *group; GHashTable *glsl, *uloc; uint32_t glsl_next; GLint fetch_sampler, fetch_size; } gh;
#include "slice.h"

enum { ES2_UNITS = 8, ES2_ATTRIBS = 8, C_PROGRAM_DELETE, C_LINK, C_LINKED, C_UNIFORM };
typedef struct { uint32_t op, size; } Cmd;
typedef struct { Cmd c; GLuint id; } CId;
static struct { double read_wait_ms; } stats;
static uint64_t submitted;
static GLuint next_id;
static struct { struct { GHashTable *glsl; } *group; GLuint program; } *es;
static void *named(GHashTable *t, GLuint name) { return name ? g_hash_table_lookup(t, GUINT_TO_POINTER(name)) : NULL; }
static void fail(GLenum e) { (void)e; assert(!"a GL error"); }
static void *emit(uint32_t op, size_t size);
static void webgl_submit(void);
static void webgl_wait(uint64_t seq, double *ms) { (void)seq; (void)ms; }
#include "es2.h"

/* The browser: a program links when both its shaders came, and has an array, a matrix and an attribute. */
static uint64_t room[512];
static GHashTable *good;
static void *emit(uint32_t op, size_t size)
{
    assert(size <= sizeof(room));
    memset(room, 0, sizeof(room));
    ((Cmd *)room)->op = op;
    return room;
}
static void webgl_submit(void)
{
    if (((Cmd *)room)->op == C_LINK) {
        CLink *c = (CLink *)room;
        if (!strcmp(c->source[0], "a vertex shader") && !strcmp(c->source[1], "a fragment shader")) {
            g_hash_table_insert(good, GUINT_TO_POINTER(c->id), g_hash_table_lookup(c->bound, "place"));
        }
        for (int i = 0; i < 2; i++) g_free(c->source[i]);
        g_hash_table_unref(c->bound);
    } else if (((Cmd *)room)->op == C_LINKED) {
        CLinked *c = (CLinked *)room;
        GLuint place = GPOINTER_TO_UINT(g_hash_table_lookup(good, GUINT_TO_POINTER(c->id)));
        if (!place) return;
        c->out->ok = true;
        variable_add(c->out->uniforms, "lights[0]", GL_FLOAT_VEC4, 2, 3, true);
        variable_add(c->out->uniforms, "matrix", GL_FLOAT_MAT4, 1, 5, true);
        variable_add(c->out->attributes, "place", GL_FLOAT_VEC4, 1, place - 1, false);
    }
}

#define glCreateShader es2_glCreateShader
#define glCreateProgram es2_glCreateProgram
#define glIsProgram es2_glIsProgram
#define glShaderSource es2_glShaderSource
#define glCompileShader es2_glCompileShader
#define glGetShaderiv es2_glGetShaderiv
#define glGetShaderSource es2_glGetShaderSource
#define glAttachShader es2_glAttachShader
#define glGetAttachedShaders es2_glGetAttachedShaders
#define glDeleteShader es2_glDeleteShader
#define glBindAttribLocation es2_glBindAttribLocation
#define glGetProgramiv es2_glGetProgramiv
#define glGetActiveAttrib es2_glGetActiveAttrib
#define glGetAttribLocation es2_glGetAttribLocation
#define glGetActiveUniform es2_glGetActiveUniform
#define glGetUniformLocation es2_glGetUniformLocation
#define glGetUniformfv es2_glGetUniformfv
#define glGetUniformiv es2_glGetUniformiv
#define glUseProgram es2_glUseProgram
#define glUniform1fv es2_glUniform1fv
#define glUniform2fv es2_glUniform2fv
#define glUniform3fv es2_glUniform3fv
#define glUniform4fv es2_glUniform4fv
#define glUniform1iv es2_glUniform1iv
#define glUniform2iv es2_glUniform2iv
#define glUniform3iv es2_glUniform3iv
#define glUniform4iv es2_glUniform4iv
#define glUniformMatrix2fv es2_glUniformMatrix2fv
#define glUniformMatrix3fv es2_glUniformMatrix3fv
#define glUniformMatrix4fv es2_glUniformMatrix4fv
#define gles_link_program es2_glLinkProgram
#define gles_fetch_link(pr)
#include "snap.h"

static GByteArray *saved(void)
{
    SnapW w = { g_byte_array_new() };
    snap_put_glsl(&w);
    return w.b;
}
#define snap_get_objects(r) snap_get_glsl(r)
#define snap_apply_gl(s) glUseProgram((s)->program)
static void restore(SnapR r, GLuint was)
{
    struct { uint32_t program; } guest = { 11 }, *h = &guest;
    struct { GLuint program; } s = { was };
    bool objects = true;
#include "current.h"
    assert(!r.bad);
}
static void new_page(void)
{
    es = g_malloc0(sizeof(*es));
    es->group = g_malloc0(sizeof(*es->group));
    memset(&gh, 0, sizeof(gh));
}

int main(void)
{
    const GLfloat light[4] = { 1, 2, 3, 4 }, matrix[16] = { [15] = 7 };
    GLuint vertex, fragment, program;

    good = g_hash_table_new(NULL, NULL);
    new_page();
    vertex = glCreateShader(GL_VERTEX_SHADER);
    fragment = glCreateShader(GL_FRAGMENT_SHADER);
    program = glCreateProgram();
    glShaderSource(vertex, 1, (const char *[]){ "a vertex shader" }, NULL);
    glShaderSource(fragment, 1, (const char *[]){ "a fragment shader" }, NULL);
    glAttachShader(program, vertex);
    glAttachShader(program, fragment);
    glBindAttribLocation(program, 2, "place");
    es2_glLinkProgram(program);
    glDeleteShader(vertex);
    glDeleteShader(fragment);
    glUseProgram(program);
    glUniform4fv(4, 1, light);
    glUniformMatrix4fv(5, 1, false, matrix);
    gh.glsl = g_hash_table_new(NULL, NULL);
    g_hash_table_insert(gh.glsl, GUINT_TO_POINTER(11), GUINT_TO_POINTER(program));

    GByteArray *first = saved();
    for (int i = 0; i < 2; i++) {
        new_page();
        restore((SnapR){ first->data, first->len, 0, false }, program);
        program = GPOINTER_TO_UINT(g_hash_table_lookup(gh.glsl, GUINT_TO_POINTER(11)));
        GLint linked = 0;
        GLfloat got[16];
        glGetProgramiv(program, GL_LINK_STATUS, &linked);
        assert(gh.fetch_sampler == -1);     /* 0 is a place: each draw then set a ninth texture for it */
        assert(es->program == program && linked && glGetAttribLocation(program, "place") == 2);
        glGetUniformfv(program, 4, got);
        assert(!memcmp(got, light, sizeof(light)));
        glGetUniformfv(program, 5, got);
        assert(!memcmp(got, matrix, sizeof(matrix)));
        GByteArray *again = saved();
        assert(again->len == first->len && !memcmp(again->data, first->data, first->len));
        g_byte_array_free(again, true);
    }

    /* and it ends with the last program that has it */
    vertex = es2_glCreateShader(GL_VERTEX_SHADER);
    es2_glAttachShader(program = glCreateProgram(), vertex);
    glDeleteShader(vertex);
    assert(es2_glIsShader(vertex));
    es2_glDeleteProgram(program);
    assert(!es2_glIsShader(vertex));
    return 0;
}
