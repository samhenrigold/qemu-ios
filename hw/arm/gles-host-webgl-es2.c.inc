/*
 * OpenGL ES 2.0 on WebGL 2, for the devices with an SGX: part of gles-host-webgl.c, whose textures, framebuffers, raster
 * state and command stream it shares. The bridge already holds the guest's buffers and fetches its arrays, so what is left
 * are shaders, programs, uniforms and the draw.
 *
 * WebGL 2 takes GLSL ES 1.00 as it is. Asking what came of a link waits for the WebGL thread, and the browser: a program
 * never seen before takes it 100 ms and more, several at the same time no longer than one.
 *
 * shortcut: no cube maps, no depth or float textures; each is refused by name, add what an app turns out to need.
 */

#define ES2_UNITS 8     /* the SGX 535's; fewer than GL_APPLE_framebuffer_fetch's emulation asks for (gles_fetch_capabilities) */
#define ES2_LOG 1024
#define GL_HALF_FLOAT_OES 0x8D61

typedef struct { char *name; GLenum type; GLint size, at; GLuint (*value)[16]; } Variable;  /* value: a uniform's, per element */
typedef struct { GArray *uniforms, *attributes; char *log; bool ok, asked; } Linked;  /* asked: the rest is known */
typedef struct {
    GLuint id;
    GLenum type;                /* of a shader; 0: a program */
    char *source;
    GLuint shader[2];
    unsigned holders;           /* programs a shader is attached to: deleted, it lasts as long as they do */
    bool deleted;
    GHashTable *bound;          /* glBindAttribLocation: name -> location + 1 */
    Linked *linked;
} Glsl;

typedef struct { Cmd c; GLuint id; char *source[2]; GHashTable *bound; } CLink;
typedef struct { Cmd c; GLuint id; Linked *out; } CLinked;
typedef struct { Cmd c; GLuint id; GLint at; GLenum type; GLsizei count; GLuint value[]; } CUniform;
typedef struct { bool on, normalized; GLint at, size; GLenum type; uint32_t stride, offset; GLfloat constant[4]; } Source;
typedef struct { Cmd c; GLuint program, fbo, tex[ES2_UNITS]; GLenum mode; uint32_t first, count, units, sources; bool indexed;
                 Source source[]; } CDraw2;

/* ------------------------------------------------------------------ the guest's side */

static void variable_clear(gpointer p)
{
    g_free(((Variable *)p)->name);
    g_free(((Variable *)p)->value);
}
static GArray *variables_new(void)
{
    GArray *a = g_array_new(false, true, sizeof(Variable));
    g_array_set_clear_func(a, variable_clear);
    return a;
}
static void linked_free(Linked *l)
{
    if (!l) return;
    g_array_unref(l->uniforms);
    g_array_unref(l->attributes);
    g_free(l->log);
    g_free(l);
}
static void glsl_free(gpointer p)
{
    Glsl *g = p;

    if (!g->type) ((CId *)emit(C_PROGRAM_DELETE, sizeof(CId)))->id = g->id;
    g_free(g->source);
    if (g->bound) g_hash_table_unref(g->bound);
    linked_free(g->linked);
    g_free(g);
}
static GHashTable *glsl_table(void)
{
    if (!es->group->glsl) es->group->glsl = g_hash_table_new_full(NULL, NULL, NULL, glsl_free);
    return es->group->glsl;
}
static Glsl *glsl(GLuint name, bool program)
{
    Glsl *g = named(glsl_table(), name);

    if (g && !g->type == program) return g;
    fail(g ? GL_INVALID_OPERATION : GL_INVALID_VALUE);
    return NULL;
}
static GLuint glsl_new(GLenum type)
{
    Glsl *g = g_new0(Glsl, 1);

    g->id = ++next_id;
    g->type = type;
    if (!type) g->bound = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    g_hash_table_insert(glsl_table(), GUINT_TO_POINTER(g->id), g);
    return g->id;
}
GLuint es2_glCreateShader(GLenum type)
{
    if (type == GL_VERTEX_SHADER || type == GL_FRAGMENT_SHADER) return glsl_new(type);
    fail(GL_INVALID_ENUM);
    return 0;
}
GLuint es2_glCreateProgram(void) { return glsl_new(0); }
GLboolean es2_glIsShader(GLuint name) { Glsl *g = named(glsl_table(), name); return g && g->type; }
GLboolean es2_glIsProgram(GLuint name) { Glsl *g = named(glsl_table(), name); return g && !g->type; }
static void shader_gone(GLuint name)
{
    Glsl *s = named(glsl_table(), name);

    if (s && s->deleted && !s->holders) g_hash_table_remove(glsl_table(), GUINT_TO_POINTER(name));
}
static void detach(GLuint *at)
{
    Glsl *s = named(glsl_table(), *at);

    if (s) s->holders--;
    shader_gone(*at);
    *at = 0;
}
void es2_glDeleteShader(GLuint name)
{
    Glsl *s = name ? glsl(name, false) : NULL;

    if (!s) return;
    s->deleted = true;
    shader_gone(name);
}
void es2_glDeleteProgram(GLuint name)
{
    Glsl *p = name ? glsl(name, true) : NULL;

    if (!p) return;
    for (int i = 0; i < 2; i++) if (p->shader[i]) detach(&p->shader[i]);
    if (es->program == name) es->program = 0;
    g_hash_table_remove(glsl_table(), GUINT_TO_POINTER(name));
}
void es2_glShaderSource(GLuint name, GLsizei n, const GLchar *const *text, const GLint *length)
{
    Glsl *g = glsl(name, false);
    GString *s = g_string_new(NULL);

    for (GLsizei i = 0; i < n; i++) g_string_append_len(s, text[i], length && length[i] >= 0 ? length[i] : -1);
    if (g) g_free(g->source);
    if (g) g->source = g_string_free(s, false);
    else g_string_free(s, true);
}
/* shortcut: a shader always compiles, and a program with a bad one does not link: one wait for the browser, not three. */
void es2_glCompileShader(GLuint name) { glsl(name, false); }
void es2_glGetShaderiv(GLuint name, GLenum p, GLint *v)
{
    Glsl *g = glsl(name, false);

    if (!g) return;
    *v = p == GL_SHADER_TYPE ? (GLint)g->type : p == GL_COMPILE_STATUS ? GL_TRUE :
         p == GL_DELETE_STATUS ? g->deleted :
         p == GL_SHADER_SOURCE_LENGTH ? (g->source ? (GLint)strlen(g->source) + 1 : 0) : 0;
}
static void text_out(const char *s, GLsizei size, GLsizei *length, GLchar *out)
{
    if (size > 0) g_strlcpy(out, s ?: "", size);
    if (length) *length = size > 0 ? strlen(out) : 0;
}
void es2_glGetShaderInfoLog(GLuint name, GLsizei size, GLsizei *length, GLchar *out) { text_out("", size, length, out); }
void es2_glGetShaderSource(GLuint name, GLsizei size, GLsizei *length, GLchar *out)
{
    Glsl *g = glsl(name, false);
    text_out(g ? g->source : "", size, length, out);
}
static GLuint *attachment(Glsl *p, Glsl *s) { return &p->shader[s->type == GL_FRAGMENT_SHADER]; }
void es2_glAttachShader(GLuint program, GLuint shader)
{
    Glsl *p = glsl(program, true), *s = glsl(shader, false);

    if (!p || !s) return;
    if (*attachment(p, s)) fail(GL_INVALID_OPERATION);
    else { *attachment(p, s) = shader; s->holders++; }
}
void es2_glDetachShader(GLuint program, GLuint shader)
{
    Glsl *p = glsl(program, true);

    for (int i = 0; p && i < 2; i++) if (shader && p->shader[i] == shader) detach(&p->shader[i]);
}
void es2_glGetAttachedShaders(GLuint program, GLsizei most, GLsizei *count, GLuint *out)
{
    Glsl *p = glsl(program, true);
    GLsizei n = 0;

    for (int i = 0; p && i < 2; i++) if (p->shader[i] && n < most) out[n++] = p->shader[i];
    if (count) *count = n;
}
void es2_glBindAttribLocation(GLuint program, GLuint at, const GLchar *name)
{
    Glsl *p = glsl(program, true);

    if (at >= ES2_ATTRIBS) fail(GL_INVALID_VALUE);
    else if (p) g_hash_table_insert(p->bound, g_strdup(name), GUINT_TO_POINTER(at + 1));
}
void es2_glLinkProgram(GLuint program)
{
    Glsl *p = glsl(program, true), *s[2];
    GHashTableIter it;
    gpointer name, at;
    CLink *c;

    if (!p) return;
    linked_free(p->linked);
    p->linked = g_new0(Linked, 1);
    p->linked->uniforms = variables_new();
    p->linked->attributes = variables_new();
    for (int i = 0; i < 2; i++) {
        s[i] = named(glsl_table(), p->shader[i]);
        if (!s[i] || !s[i]->source) { p->linked->log = g_strdup("a shader is missing"); p->linked->asked = true; return; }
    }
    c = emit(C_LINK, sizeof(*c));
    c->id = p->id;
    for (int i = 0; i < 2; i++) c->source[i] = g_strdup(s[i]->source);
    c->bound = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    g_hash_table_iter_init(&it, p->bound);
    while (g_hash_table_iter_next(&it, &name, &at)) g_hash_table_insert(c->bound, g_strdup(name), at);
    webgl_submit();
}
static Linked *asked(Glsl *p)
{
    CLinked *c;

    if (!p || !p->linked || p->linked->asked) return p ? p->linked : NULL;
    c = emit(C_LINKED, sizeof(*c));
    c->id = p->id;
    c->out = p->linked;
    webgl_submit();
    webgl_wait(submitted, &stats.read_wait_ms);
    p->linked->asked = true;
    return p->linked;
}
static Linked *linked(GLuint program)
{
    Glsl *p = glsl(program, true);
    Linked *l = asked(p);

    if (l && l->ok) return l;
    if (p) fail(GL_INVALID_OPERATION);
    return NULL;
}
void es2_glGetProgramiv(GLuint program, GLenum pname, GLint *v)
{
    Glsl *p = glsl(program, true);
    Linked *l = asked(p);
    GArray *a = !l ? NULL : pname == GL_ACTIVE_UNIFORMS || pname == GL_ACTIVE_UNIFORM_MAX_LENGTH ? l->uniforms : l->attributes;

    if (!p) return;
    *v = 0;
    switch (pname) {
    case GL_LINK_STATUS: case GL_VALIDATE_STATUS: *v = l && l->ok; break;
    case GL_INFO_LOG_LENGTH: *v = l && l->log ? strlen(l->log) + 1 : 0; break;
    case GL_ATTACHED_SHADERS: *v = !!p->shader[0] + !!p->shader[1]; break;
    case GL_ACTIVE_UNIFORMS: case GL_ACTIVE_ATTRIBUTES: *v = a ? a->len : 0; break;
    case GL_ACTIVE_UNIFORM_MAX_LENGTH: case GL_ACTIVE_ATTRIBUTE_MAX_LENGTH:
        for (guint i = 0; a && i < a->len; i++) *v = MAX(*v, (GLint)strlen(g_array_index(a, Variable, i).name) + 1);
        break;
    case GL_DELETE_STATUS: break;
    default: fail(GL_INVALID_ENUM);
    }
}
void es2_glGetProgramInfoLog(GLuint program, GLsizei size, GLsizei *length, GLchar *out)
{
    Glsl *p = glsl(program, true);
    Linked *l = asked(p);
    text_out(l ? l->log : "", size, length, out);
}
void es2_glValidateProgram(GLuint program) { glsl(program, true); }
void es2_glUseProgram(GLuint program) { if (!program || linked(program)) es->program = program; }

static void active(GArray *a, GLuint i, GLsizei size, GLsizei *length, GLint *count, GLenum *type, GLchar *name)
{
    Variable *v = i < a->len ? &g_array_index(a, Variable, i) : NULL;

    if (!v) { fail(GL_INVALID_VALUE); return; }
    text_out(v->name, size, length, name);
    *count = v->size;
    *type = v->type;
}
void es2_glGetActiveUniform(GLuint program, GLuint i, GLsizei size, GLsizei *length, GLint *count, GLenum *type, GLchar *name)
{
    Linked *l = linked(program);
    if (l) active(l->uniforms, i, size, length, count, type, name);
}
void es2_glGetActiveAttrib(GLuint program, GLuint i, GLsizei size, GLsizei *length, GLint *count, GLenum *type, GLchar *name)
{
    Linked *l = linked(program);
    if (l) active(l->attributes, i, size, length, count, type, name);
}
/* `name`, or an array's `name[i]`, which GL lists as `name[0]`. */
static GLint location(GArray *a, const char *name)
{
    const char *bracket = strchr(name, '[');
    size_t n = bracket ? (size_t)(bracket - name) : strlen(name);
    GLint element = bracket ? atoi(bracket + 1) : 0;

    for (guint i = 0; i < a->len; i++) {
        Variable *v = &g_array_index(a, Variable, i);
        if (!strcmp(v->name, name)) return v->at;
        if (!strncmp(v->name, name, n) && !strcmp(v->name + n, "[0]") && element >= 0 && element < v->size) return v->at + element;
    }
    return -1;
}
GLint es2_glGetUniformLocation(GLuint program, const GLchar *name)
{
    Linked *l = linked(program);
    return l ? location(l->uniforms, name) : -1;
}
GLint es2_glGetAttribLocation(GLuint program, const GLchar *name)
{
    Linked *l = linked(program);
    return l ? location(l->attributes, name) : -1;
}

static unsigned words(GLenum type)
{
    switch (type) {
    case GL_FLOAT_VEC2: case GL_INT_VEC2: case GL_BOOL_VEC2: return 2;
    case GL_FLOAT_VEC3: case GL_INT_VEC3: case GL_BOOL_VEC3: return 3;
    case GL_FLOAT_VEC4: case GL_INT_VEC4: case GL_BOOL_VEC4: case GL_FLOAT_MAT2: return 4;
    case GL_FLOAT_MAT3: return 9;
    case GL_FLOAT_MAT4: return 16;
    default: return 1;
    }
}
static Variable *uniform_at(Linked *l, GLint at, GLint *element)
{
    for (guint i = 0; l && i < l->uniforms->len; i++) {
        Variable *v = &g_array_index(l->uniforms, Variable, i);
        *element = at - v->at;
        if (*element >= 0 && *element < v->size) return v;
    }
    return NULL;
}
/* `type` is the call's: the value's words are kept as they came, and sent only when they changed. */
static void uniform(GLenum type, GLint at, GLsizei count, const void *value)
{
    Linked *l = es->program ? linked(es->program) : NULL;
    GLint element;
    Variable *v = uniform_at(l, at, &element);
    unsigned n = words(type);
    bool changed = false;
    CUniform *c;

    if (!es->program) fail(GL_INVALID_OPERATION);
    if (!l || at == -1) return;
    if (!v || words(v->type) != n || count < 0) { fail(GL_INVALID_OPERATION); return; }
    count = MIN(count, v->size - element);
    for (GLsizei i = 0; i < count; i++) {
        const uint8_t *from = (const uint8_t *)value + i * n * 4;
        changed |= memcmp(v->value[element + i], from, n * 4) != 0;
        memcpy(v->value[element + i], from, n * 4);
    }
    if (!changed) return;
    c = emit(C_UNIFORM, sizeof(*c) + count * n * 4);
    c->id = es->program; c->at = at; c->type = type; c->count = count;
    memcpy(c->value, value, count * n * 4);
}
static void floats(unsigned n, GLint at, GLfloat x, GLfloat y, GLfloat z, GLfloat w)
{
    static const GLenum types[] = { GL_FLOAT, GL_FLOAT_VEC2, GL_FLOAT_VEC3, GL_FLOAT_VEC4 };
    uniform(types[n - 1], at, 1, (GLfloat[4]){ x, y, z, w });
}
static void ints(unsigned n, GLint at, GLint x, GLint y, GLint z, GLint w)
{
    static const GLenum types[] = { GL_INT, GL_INT_VEC2, GL_INT_VEC3, GL_INT_VEC4 };
    uniform(types[n - 1], at, 1, (GLint[4]){ x, y, z, w });
}
void es2_glUniform1f(GLint at, GLfloat x) { floats(1, at, x, 0, 0, 0); }
void es2_glUniform2f(GLint at, GLfloat x, GLfloat y) { floats(2, at, x, y, 0, 0); }
void es2_glUniform3f(GLint at, GLfloat x, GLfloat y, GLfloat z) { floats(3, at, x, y, z, 0); }
void es2_glUniform4f(GLint at, GLfloat x, GLfloat y, GLfloat z, GLfloat w) { floats(4, at, x, y, z, w); }
void es2_glUniform1i(GLint at, GLint x) { ints(1, at, x, 0, 0, 0); }
void es2_glUniform2i(GLint at, GLint x, GLint y) { ints(2, at, x, y, 0, 0); }
void es2_glUniform3i(GLint at, GLint x, GLint y, GLint z) { ints(3, at, x, y, z, 0); }
void es2_glUniform4i(GLint at, GLint x, GLint y, GLint z, GLint w) { ints(4, at, x, y, z, w); }
void es2_glUniform1fv(GLint at, GLsizei n, const GLfloat *v) { uniform(GL_FLOAT, at, n, v); }
void es2_glUniform2fv(GLint at, GLsizei n, const GLfloat *v) { uniform(GL_FLOAT_VEC2, at, n, v); }
void es2_glUniform3fv(GLint at, GLsizei n, const GLfloat *v) { uniform(GL_FLOAT_VEC3, at, n, v); }
void es2_glUniform4fv(GLint at, GLsizei n, const GLfloat *v) { uniform(GL_FLOAT_VEC4, at, n, v); }
void es2_glUniform1iv(GLint at, GLsizei n, const GLint *v) { uniform(GL_INT, at, n, v); }
void es2_glUniform2iv(GLint at, GLsizei n, const GLint *v) { uniform(GL_INT_VEC2, at, n, v); }
void es2_glUniform3iv(GLint at, GLsizei n, const GLint *v) { uniform(GL_INT_VEC3, at, n, v); }
void es2_glUniform4iv(GLint at, GLsizei n, const GLint *v) { uniform(GL_INT_VEC4, at, n, v); }
static void matrix(GLenum type, GLint at, GLsizei n, GLboolean transpose, const GLfloat *v)
{
    if (transpose) fail(GL_INVALID_VALUE);      /* as ES 2.0 has it */
    else uniform(type, at, n, v);
}
void es2_glUniformMatrix2fv(GLint at, GLsizei n, GLboolean t, const GLfloat *v) { matrix(GL_FLOAT_MAT2, at, n, t, v); }
void es2_glUniformMatrix3fv(GLint at, GLsizei n, GLboolean t, const GLfloat *v) { matrix(GL_FLOAT_MAT3, at, n, t, v); }
void es2_glUniformMatrix4fv(GLint at, GLsizei n, GLboolean t, const GLfloat *v) { matrix(GL_FLOAT_MAT4, at, n, t, v); }
static void get_uniform(GLuint program, GLint at, void *out)
{
    GLint element;
    Variable *v = uniform_at(linked(program), at, &element);

    if (v) memcpy(out, v->value[element], words(v->type) * 4);
    else fail(GL_INVALID_OPERATION);
}
void es2_glGetUniformfv(GLuint program, GLint at, GLfloat *v) { get_uniform(program, at, v); }
void es2_glGetUniformiv(GLuint program, GLint at, GLint *v) { get_uniform(program, at, v); }

void es2_glVertexAttrib4fv(GLuint i, const GLfloat *v)
{
    if (i < ES2_ATTRIBS) memcpy(es->attrib[i].constant, v, 16);
    else fail(GL_INVALID_VALUE);
}
void es2_glVertexAttribPointer(GLuint i, GLint size, GLenum type, GLboolean normalized, GLsizei stride, const void *p)
{
    unsigned each = type == GL_FLOAT ? 4 : type == GL_BYTE || type == GL_UNSIGNED_BYTE ? 1 :
                    type == GL_SHORT || type == GL_UNSIGNED_SHORT || type == GL_HALF_FLOAT_OES ? 2 : 0;

    if (i >= ES2_ATTRIBS || size < 1 || size > 4 || stride < 0) { fail(GL_INVALID_VALUE); return; }
    if (!each) { fail(GL_INVALID_ENUM); return; }
    es->attrib[i].array = (Array){ .p = p, .size = size, .type = type, .stride = stride ?: size * each, .on = es->attrib[i].array.on };
    es->attrib[i].normalized = normalized;
    es->attrib[i].bytes = size * each;
}
void es2_glEnableVertexAttribArray(GLuint i) { if (i < ES2_ATTRIBS) es->attrib[i].array.on = true; }
void es2_glDisableVertexAttribArray(GLuint i) { if (i < ES2_ATTRIBS) es->attrib[i].array.on = false; }
void es2_glGetVertexAttribfv(GLuint i, GLenum p, GLfloat *v)
{
    if (i < ES2_ATTRIBS && p == GL_CURRENT_VERTEX_ATTRIB) memcpy(v, es->attrib[i].constant, 16);
    else fail(GL_INVALID_ENUM);
}
void es2_glBlendColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a)
{
    memcpy(es->raster.blend_color, (GLfloat[4]){ clamp01(r), clamp01(g), clamp01(b), clamp01(a) }, 16);
}
void es2_glStencilFuncSeparate(GLenum face, GLenum f, GLint ref, GLuint mask) { stencil_func(face, f, ref, mask); }
void es2_glStencilMaskSeparate(GLenum face, GLuint mask) { stencil_mask(face, mask); }
void es2_glStencilOpSeparate(GLenum face, GLenum f, GLenum zf, GLenum zp) { stencil_op(face, f, zf, zp); }

static unsigned get2(GLenum p, double v[16])
{
    switch (p) {
    case GL_CURRENT_PROGRAM: v[0] = es->program; return 1;
    case GL_MAX_VERTEX_ATTRIBS: v[0] = ES2_ATTRIBS; return 1;
    case GL_MAX_TEXTURE_IMAGE_UNITS: case GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS: v[0] = ES2_UNITS; return 1;
    case GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS: v[0] = 0; return 1;
    case GL_MAX_VERTEX_UNIFORM_VECTORS: v[0] = 128; return 1;
    case GL_MAX_FRAGMENT_UNIFORM_VECTORS: v[0] = 64; return 1;
    case GL_MAX_VARYING_VECTORS: v[0] = 8; return 1;
    case GL_SHADER_COMPILER: v[0] = 1; return 1;
    case GL_NUM_SHADER_BINARY_FORMATS: v[0] = 0; return 1;
    case GL_BLEND_COLOR: for (int i = 0; i < 4; i++) v[i] = es->raster.blend_color[i]; return 4;
    case GL_STENCIL_BACK_FUNC: v[0] = es->raster.stencil[1].func; return 1;
    case GL_STENCIL_BACK_REF: v[0] = es->raster.stencil[1].ref; return 1;
    case GL_STENCIL_BACK_VALUE_MASK: v[0] = (GLint)es->raster.stencil[1].mask; return 1;
    case GL_STENCIL_BACK_WRITEMASK: v[0] = (GLint)es->raster.stencil[1].write; return 1;
    case GL_STENCIL_BACK_FAIL: v[0] = es->raster.stencil[1].op[0]; return 1;
    case GL_STENCIL_BACK_PASS_DEPTH_FAIL: v[0] = es->raster.stencil[1].op[1]; return 1;
    case GL_STENCIL_BACK_PASS_DEPTH_PASS: v[0] = es->raster.stencil[1].op[2]; return 1;
    case GL_TEXTURE_BINDING_CUBE_MAP: v[0] = 0; return 1;
    case GL_MAX_CUBE_MAP_TEXTURE_SIZE: v[0] = 2048; return 1;
    default: return 0;
    }
}

static void draw2(GLenum mode, uint32_t n, uint32_t count, const void *index, GLenum itype)
{
    Linked *l = es->program ? linked(es->program) : NULL;
    bool alpha = true;
    GLuint color, fbo = target_fbo(&alpha, &color), tex[ES2_UNITS] = { 0 };
    uint32_t units = 0, first;
    CDraw2 *c;
    size_t size;

    if (!es->program) fail(GL_INVALID_OPERATION);
    if (!l || !fbo) return;
    if (mode > GL_TRIANGLE_FAN) { fail(GL_INVALID_ENUM); return; }
    const Stencil *face = es->raster.stencil;
    if ((es->raster.on & RASTER_STENCIL) && (face[0].ref != face[1].ref ||
        (((face[0].mask ^ face[1].mask) | (face[0].write ^ face[1].write)) & 0xff))) refuse("stencil-back");
    for (guint i = 0; i < l->uniforms->len; i++) {
        Variable *v = &g_array_index(l->uniforms, Variable, i);
        if (v->type == GL_SAMPLER_CUBE) refuse("cube-map");
        if (v->type != GL_SAMPLER_2D) continue;
        for (GLint k = 0; k < v->size; k++) {
            GLuint u = v->value[k][0];
            unsigned base;
            if (u >= ES2_UNITS) { fail(GL_INVALID_OPERATION); return; }
            units |= 1u << u;
            tex[u] = sampled_tex(bound_tex(u), &base);
            if (tex[u] && tex[u] == color) { refuse("texture-is-target"); tex[u] = 0; }
        }
    }
    record_raster(alpha);

    size = sizeof(*c) + l->attributes->len * sizeof(Source);
    c = emit(C_DRAW2, size);
    c->program = es->program; c->fbo = fbo; c->mode = mode; c->count = count; c->units = units;
    memcpy(c->tex, tex, sizeof(tex));
    for (guint i = 0; i < l->attributes->len; i++) {
        GLint at = g_array_index(l->attributes, Variable, i).at;
        Attrib *a = at >= 0 && at < ES2_ATTRIBS ? &es->attrib[at] : NULL;
        Source *s;
        uint8_t *to;

        if (!a) continue;
        s = &c->source[c->sources++];
        s->at = at;
        memcpy(s->constant, a->constant, 16);
        if (!a->array.on || !a->array.p) continue;
        s->on = true; s->normalized = a->normalized; s->size = a->array.size;
        s->type = a->array.type == GL_HALF_FLOAT_OES ? GL_HALF_FLOAT : a->array.type;
        s->stride = ROUND_UP(a->bytes, 4);
        s->offset = batch->verts->len;
        g_byte_array_set_size(batch->verts, s->offset + n * s->stride);
        to = batch->verts->data + s->offset;
        for (uint32_t k = 0; k < n; k++) memcpy(to + k * s->stride, a->array.p + (size_t)k * a->array.stride, a->bytes);
    }
    /* draw() counts in whole vertices of its own from the buffer's start */
    first = batch->verts->len;
    g_byte_array_set_size(batch->verts, DIV_ROUND_UP(first, sizeof(Vertex)) * sizeof(Vertex));
    if (index) {
        uint32_t *out;
        c->indexed = true;
        c->first = batch->index->len;
        g_array_set_size(batch->index, c->first + count);
        out = &g_array_index(batch->index, uint32_t, c->first);
        for (uint32_t i = 0; i < count; i++) out[i] = index_at(index, itype, i);
    }
    stats.draws++;
    if (batch->verts->len > 4 * MiB || batch->cmds->len > MiB) webgl_submit();
}

/* ------------------------------------------------------------------ the WebGL thread's side */

/* WebGL 2 has the extensions for derivatives and explicit levels only in GLSL ES 3.00. */
static char *glsl_300(const char *source, bool fragment)
{
    static const char *const names[][2] = {
        { "\\battribute\\b", "in" }, { "\\btexture2DProjLodEXT\\b", "textureProjLod" }, { "\\btexture2DLodEXT\\b", "textureLod" },
        { "\\btexture2DProjGradEXT\\b", "textureProjGrad" }, { "\\btexture2DGradEXT\\b", "textureGrad" },
        { "\\btexture2DProj\\b", "textureProj" }, { "\\btexture2DLod\\b", "textureLod" }, { "\\btexture2D\\b", "texture" },
        { "\\btextureCube\\b", "texture" }, { "\\bgl_FragColor\\b|\\bgl_FragData\\s*\\[\\s*0\\s*\\]", "es2_color" },
        { "(?m)^[ \\t]*#[ \\t]*(extension|version)[^\\n]*", "" },
    };
    g_autofree char *s = g_strdup(source);
    g_autoptr(GRegex) varying = g_regex_new("\\bvarying\\b", 0, 0, NULL);
    g_autofree char *out = NULL;

    for (unsigned i = 0; i < ARRAY_SIZE(names); i++) {
        g_autoptr(GRegex) r = g_regex_new(names[i][0], 0, 0, NULL);
        char *next = g_regex_replace_literal(r, s, -1, 0, names[i][1], 0, NULL);
        g_free(s);
        s = next;
    }
    out = g_regex_replace_literal(varying, s, -1, 0, fragment ? "in" : "out", 0, NULL);
    return g_strconcat("#version 300 es\n#define GL_OES_standard_derivatives 1\n#define GL_EXT_shader_texture_lod 1\n",
                       fragment ? "out highp vec4 es2_color;\n" : "", out, NULL);
}
/* A state saved on a Mac holds the shaders as its desktop GL had them (gles_es2_glsl): GLSL 1.20 with the precision
 * qualifiers defined away and the statements left out. */
static char *glsl_saved(const char *source, bool fragment)
{
    static const char head[] = "#version 120\n";
    g_autoptr(GRegex) empty = g_regex_new("(?m)^#define (lowp|mediump|highp)$", 0, 0, NULL);

    if (!g_str_has_prefix(source, head)) return g_strdup(source);
    g_autofree char *rest = g_regex_replace_literal(empty, source + strlen(head), -1, 0, "", 0, NULL);
    /* after the extensions, which have to come first */
    size_t at = 0;
    for (const char *p = rest; (p = strstr(p, "#extension")); at = p - rest) p = strchrnul(p, '\n');
    return g_strdup_printf("%.*s\n%s%s", (int)at, rest, fragment ? "precision highp float;\n" : "", rest + at);
}
static void variable_add(GArray *a, const char *name, GLenum type, GLint size, GLint at, bool value)
{
    Variable v = { .name = g_strdup(name), .type = type, .size = size, .at = at };

    if (value) v.value = g_malloc0(size * sizeof(*v.value));
    g_array_append_val(a, v);
}
/* As the fixed function's shaders with IT_WEBGL_SALT; in the last function there is, before its end. */
static char *glsl_salted(char *text, bool fragment)
{
    const char *end = salt ? strrchr(text, '}') : NULL;
    char *out;

    if (!end) return text;
    out = g_strdup_printf("%.*sif (%s.x == -%d.0) %s;\n%s", (int)(end - text), text,
                          fragment ? "gl_FragCoord" : "gl_Position", salt, fragment ? "discard" : "gl_Position = vec4(0)", end);
    g_free(text);
    return out;
}
static void run_link(CLink *c)
{
    double t0 = emscripten_get_now();
    GLuint *name = name_of(c->id);
    GHashTableIter it;
    gpointer key, at;
    bool newer = strstr(c->source[1], "GL_OES_standard_derivatives") || strstr(c->source[1], "_shader_texture_lod");

    if (*name && gl.program == *name) glUseProgram(gl.program = 0);
    if (*name) glDeleteProgram(*name);
    *name = glCreateProgram();
    for (int i = 0; i < 2; i++) {
        g_autofree char *source = glsl_saved(c->source[i], i), *text = glsl_salted(newer ? glsl_300(source, i) : g_strdup(source), i);
        const char *p = text;
        GLuint shader = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
        glShaderSource(shader, 1, &p, NULL);
        glCompileShader(shader);
        glAttachShader(*name, shader);
        glDeleteShader(shader);     /* with the program */
        g_free(c->source[i]);
    }
    g_hash_table_iter_init(&it, c->bound);
    while (g_hash_table_iter_next(&it, &key, &at)) glBindAttribLocation(*name, GPOINTER_TO_UINT(at) - 1, key);
    g_hash_table_unref(c->bound);
    glLinkProgram(*name);
    stats.programs++;
    stats.compile_ms += emscripten_get_now() - t0;
}
static void run_linked(CLinked *c)
{
    double t0 = emscripten_get_now();
    GLuint *name = name_of(c->id), shader[2] = { 0 };
    Linked *l = c->out;
    GLint ok = 0, n = 0;

    glGetProgramiv(*name, GL_LINK_STATUS, &ok);
    l->ok = ok;
    if (!ok) {
        char log[3][ES2_LOG] = { "", "", "" }, source[2][8192] = { "", "" };
        glGetAttachedShaders(*name, 2, &n, shader);
        for (int i = 0; i < n; i++) {
            glGetShaderInfoLog(shader[i], ES2_LOG, NULL, log[i]);
            glGetShaderSource(shader[i], sizeof(source[i]), NULL, source[i]);
        }
        glGetProgramInfoLog(*name, ES2_LOG, NULL, log[2]);
        l->log = g_strconcat(log[0], log[1], log[2], NULL);
        fprintf(stderr, "[webgl] A GUEST'S PROGRAM DOES NOT LINK: %s\n%s\n----\n%s\n", l->log, source[0], source[1]);
    } else {
        char text[256];
        GLint size;
        GLenum type;
        glGetProgramiv(*name, GL_ACTIVE_UNIFORMS, &n);
        for (GLint i = 0; i < n; i++) {
            glGetActiveUniform(*name, i, sizeof(text), NULL, &size, &type, text);
            variable_add(l->uniforms, text, type, size, glGetUniformLocation(*name, text), true);
        }
        glGetProgramiv(*name, GL_ACTIVE_ATTRIBUTES, &n);
        for (GLint i = 0; i < n; i++) {
            glGetActiveAttrib(*name, i, sizeof(text), NULL, &size, &type, text);
            variable_add(l->attributes, text, type, size, glGetAttribLocation(*name, text), false);
        }
    }
    stats.compile_ms += emscripten_get_now() - t0;
}
static void use_guest_program(GLuint id)
{
    GLuint name = *name_of(id);
    if (gl.program != name) glUseProgram(gl.program = name);
}
static void run_uniform(const CUniform *c)
{
    const GLfloat *f = (const GLfloat *)c->value;
    const GLint *i = (const GLint *)c->value;

    use_guest_program(c->id);
    switch (c->type) {
    case GL_FLOAT: glUniform1fv(c->at, c->count, f); break;
    case GL_FLOAT_VEC2: glUniform2fv(c->at, c->count, f); break;
    case GL_FLOAT_VEC3: glUniform3fv(c->at, c->count, f); break;
    case GL_FLOAT_VEC4: glUniform4fv(c->at, c->count, f); break;
    case GL_INT: glUniform1iv(c->at, c->count, i); break;
    case GL_INT_VEC2: glUniform2iv(c->at, c->count, i); break;
    case GL_INT_VEC3: glUniform3iv(c->at, c->count, i); break;
    case GL_INT_VEC4: glUniform4iv(c->at, c->count, i); break;
    case GL_FLOAT_MAT2: glUniformMatrix2fv(c->at, c->count, false, f); break;
    case GL_FLOAT_MAT3: glUniformMatrix3fv(c->at, c->count, false, f); break;
    case GL_FLOAT_MAT4: glUniformMatrix4fv(c->at, c->count, false, f); break;
    }
}
static void run_draw2(const CDraw2 *c)
{
    static uint32_t enabled;

    use_guest_program(c->program);
    use_fbo(*name_of(c->fbo));
    set_raster(&gl.want);
    for (unsigned u = 0; u < ES2_UNITS; u++) if (c->units & 1u << u) use_tex(u, c->tex[u]);
    if (!gl.guest_vao) {
        glGenVertexArrays(1, &gl.guest_vao);
        glBindVertexArray(gl.guest_vao);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, gl.ibo);
    } else {
        glBindVertexArray(gl.guest_vao);
    }
    for (unsigned i = 0; i < c->sources; i++) {
        const Source *s = &c->source[i];
        uint32_t bit = 1u << s->at;

        if (s->on && !(enabled & bit)) glEnableVertexAttribArray(s->at);
        if (!s->on && enabled & bit) glDisableVertexAttribArray(s->at);
        enabled = s->on ? enabled | bit : enabled & ~bit;
        if (s->on) glVertexAttribPointer(s->at, s->size, s->type, s->normalized, s->stride, (void *)(uintptr_t)s->offset);
        else glVertexAttrib4fv(s->at, s->constant);
    }
    /* an array left on by another program is checked for its length too */
    for (uint32_t rest = enabled; rest; rest &= rest - 1) {
        unsigned at = ctz32(rest);
        bool used = false;
        for (unsigned i = 0; i < c->sources; i++) used |= c->source[i].at == (GLint)at;
        if (!used) { glDisableVertexAttribArray(at); enabled &= ~(1u << at); }
    }
    if (c->indexed) glDrawElements(c->mode, c->count, GL_UNSIGNED_INT, (void *)(uintptr_t)(c->first * 4));
    else glDrawArrays(c->mode, 0, c->count);
    glBindVertexArray(gl.vao);
}
