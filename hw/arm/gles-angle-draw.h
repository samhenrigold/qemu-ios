/* Drawing parity helpers for ANGLE backends lacking native wide/smooth lines
 * (Metal, D3D11) or color logic ops (Metal, D3D11).
 * Pure geometry/math and logic-op helpers are always compiled so slice tests
 * can exercise them directly; runtime ANGLE wrappers compile under GLES_HOST_ANGLE. */
#ifndef HW_ARM_GLES_ANGLE_DRAW_H
#define HW_ARM_GLES_ANGLE_DRAW_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define GLES_ANGLE_MAX_LINE_WIDTH 64.0f
#define GLES_ANGLE_ES1_TEX_UNITS 4u

static inline bool gles_angle_is_line_mode(GLenum mode)
{
    return mode == GL_LINES || mode == GL_LINE_STRIP || mode == GL_LINE_LOOP;
}

static inline uint32_t gles_angle_line_segments(GLenum mode, uint32_t count)
{
    switch (mode) {
    case GL_LINES:
        return count / 2;
    case GL_LINE_STRIP:
        return count >= 2 ? count - 1 : 0;
    case GL_LINE_LOOP:
        return count >= 2 ? count : 0;
    default:
        return 0;
    }
}

static inline void gles_angle_line_segment_indices(GLenum mode, uint32_t count,
                                                   uint32_t seg,
                                                   uint32_t *i0, uint32_t *i1)
{
    switch (mode) {
    case GL_LINES:
        *i0 = seg * 2;
        *i1 = seg * 2 + 1;
        break;
    case GL_LINE_STRIP:
        *i0 = seg;
        *i1 = seg + 1;
        break;
    case GL_LINE_LOOP:
        *i0 = seg;
        *i1 = (seg + 1) % count;
        break;
    default:
        *i0 = 0;
        *i1 = 0;
        break;
    }
}

static inline void gles_angle_mat4_mul_vec4(const float m[16], const float v[4],
                                            float out[4])
{
    float r[4];
    for (unsigned i = 0; i < 4; i++) {
        r[i] = m[i] * v[0] + m[4 + i] * v[1] + m[8 + i] * v[2] +
               m[12 + i] * v[3];
    }
    memcpy(out, r, sizeof(r));
}

/* Column-major 4x4 matrix inverse; returns false if singular. */
static bool gles_angle_invert4x4(const float m[16], float inv[16])
{
    double o[16];
    o[0] = (double)m[5] * m[10] * m[15] - (double)m[5] * m[11] * m[14] -
           (double)m[9] * m[6] * m[15] + (double)m[9] * m[7] * m[14] +
           (double)m[13] * m[6] * m[11] - (double)m[13] * m[7] * m[10];
    o[4] = -(double)m[4] * m[10] * m[15] + (double)m[4] * m[11] * m[14] +
           (double)m[8] * m[6] * m[15] - (double)m[8] * m[7] * m[14] -
           (double)m[12] * m[6] * m[11] + (double)m[12] * m[7] * m[10];
    o[8] = (double)m[4] * m[9] * m[15] - (double)m[4] * m[11] * m[13] -
           (double)m[8] * m[5] * m[15] + (double)m[8] * m[7] * m[13] +
           (double)m[12] * m[5] * m[11] - (double)m[12] * m[7] * m[9];
    o[12] = -(double)m[4] * m[9] * m[14] + (double)m[4] * m[10] * m[13] +
            (double)m[8] * m[5] * m[14] - (double)m[8] * m[6] * m[13] -
            (double)m[12] * m[5] * m[10] + (double)m[12] * m[6] * m[9];
    o[1] = -(double)m[1] * m[10] * m[15] + (double)m[1] * m[11] * m[14] +
           (double)m[9] * m[2] * m[15] - (double)m[9] * m[3] * m[14] -
           (double)m[13] * m[2] * m[11] + (double)m[13] * m[3] * m[10];
    o[5] = (double)m[0] * m[10] * m[15] - (double)m[0] * m[11] * m[14] -
           (double)m[8] * m[2] * m[15] + (double)m[8] * m[3] * m[14] +
           (double)m[12] * m[2] * m[11] - (double)m[12] * m[3] * m[10];
    o[9] = -(double)m[0] * m[9] * m[15] + (double)m[0] * m[11] * m[13] +
           (double)m[8] * m[1] * m[15] - (double)m[8] * m[3] * m[13] -
           (double)m[12] * m[1] * m[11] + (double)m[12] * m[3] * m[9];
    o[13] = (double)m[0] * m[9] * m[14] - (double)m[0] * m[10] * m[13] -
            (double)m[8] * m[1] * m[14] + (double)m[8] * m[2] * m[13] +
            (double)m[12] * m[1] * m[10] - (double)m[12] * m[2] * m[9];
    o[2] = (double)m[1] * m[6] * m[15] - (double)m[1] * m[7] * m[14] -
           (double)m[5] * m[2] * m[15] + (double)m[5] * m[3] * m[14] +
           (double)m[13] * m[2] * m[7] - (double)m[13] * m[3] * m[6];
    o[6] = -(double)m[0] * m[6] * m[15] + (double)m[0] * m[7] * m[14] +
           (double)m[4] * m[2] * m[15] - (double)m[4] * m[3] * m[14] -
           (double)m[12] * m[2] * m[7] + (double)m[12] * m[3] * m[6];
    o[10] = (double)m[0] * m[5] * m[15] - (double)m[0] * m[7] * m[13] -
            (double)m[4] * m[1] * m[15] + (double)m[4] * m[3] * m[13] +
            (double)m[12] * m[1] * m[7] - (double)m[12] * m[3] * m[5];
    o[14] = -(double)m[0] * m[5] * m[14] + (double)m[0] * m[6] * m[13] +
            (double)m[4] * m[1] * m[14] - (double)m[4] * m[2] * m[13] -
            (double)m[12] * m[1] * m[6] + (double)m[12] * m[2] * m[5];
    o[3] = -(double)m[1] * m[6] * m[11] + (double)m[1] * m[7] * m[10] +
           (double)m[5] * m[2] * m[11] - (double)m[5] * m[3] * m[10] -
           (double)m[9] * m[2] * m[7] + (double)m[9] * m[3] * m[6];
    o[7] = (double)m[0] * m[6] * m[11] - (double)m[0] * m[7] * m[10] -
           (double)m[4] * m[2] * m[11] + (double)m[4] * m[3] * m[10] +
           (double)m[8] * m[2] * m[7] - (double)m[8] * m[3] * m[6];
    o[11] = -(double)m[0] * m[5] * m[11] + (double)m[0] * m[7] * m[9] +
            (double)m[4] * m[1] * m[11] - (double)m[4] * m[3] * m[9] -
            (double)m[8] * m[1] * m[7] + (double)m[8] * m[3] * m[5];
    o[15] = (double)m[0] * m[5] * m[10] - (double)m[0] * m[6] * m[9] -
            (double)m[4] * m[1] * m[10] + (double)m[4] * m[2] * m[9] +
            (double)m[8] * m[1] * m[6] - (double)m[8] * m[2] * m[5];

    double det = (double)m[0] * o[0] + (double)m[1] * o[4] +
                 (double)m[2] * o[8] + (double)m[3] * o[12];
    if (fabs(det) < 1e-12) {
        return false;
    }
    double inv_det = 1.0 / det;
    for (unsigned i = 0; i < 16; i++) {
        inv[i] = (float)(o[i] * inv_det);
    }
    return true;
}

/* Row-major inverse-transpose of the upper 3x3 of a column-major 4x4 matrix. */
static void gles_angle_mat3_invtr(const float m[16], float out[9])
{
    float a = m[0], b = m[4], c = m[8];
    float d = m[1], e = m[5], f = m[9];
    float g = m[2], h = m[6], i = m[10];
    float cof[9] = {
        e * i - f * h, f * g - d * i, d * h - e * g,
        c * h - b * i, a * i - c * g, b * g - a * h,
        b * f - c * e, c * d - a * f, a * e - b * d,
    };
    float det = a * cof[0] + b * cof[1] + c * cof[2];
    for (unsigned k = 0; k < 9; k++) {
        out[k] = fabsf(det) > 1e-12f ? cof[k] / det : (k % 4 == 0 ? 1.0f : 0.0f);
    }
}

/* Clip a line segment against the homogeneous near plane (z + w >= 0) and
 * compute the perpendicular screen-space NDC offset for a 1-pixel half-width
 * unit vector (multiply by half_px for desired width).
 * Returns false if the segment is completely behind the near plane or degenerate. */
static bool gles_angle_line_quad_clip(const float clipA[4], const float clipB[4],
                                      float vw, float vh,
                                      float outA[4], float outB[4],
                                      float *out_tA, float *out_tB,
                                      float unit_ndc_perp[2])
{
    if (vw <= 0.0f || vh <= 0.0f) {
        return false;
    }
    float dA = clipA[2] + clipA[3];
    float dB = clipB[2] + clipB[3];
    if ((dA < 0.0f && dB < 0.0f) || (clipA[3] <= 0.0f && clipB[3] <= 0.0f)) {
        return false;
    }
    float tA = 0.0f, tB = 1.0f;
    float pA[4], pB[4];
    memcpy(pA, clipA, sizeof(pA));
    memcpy(pB, clipB, sizeof(pB));
    if (dA < 0.0f) {
        float denom = dA - dB;
        if (fabsf(denom) < 1e-12f) {
            return false;
        }
        tA = dA / denom;
        for (unsigned c = 0; c < 4; c++) {
            pA[c] = clipA[c] + tA * (clipB[c] - clipA[c]);
        }
    } else if (dB < 0.0f) {
        float denom = dA - dB;
        if (fabsf(denom) < 1e-12f) {
            return false;
        }
        tB = dA / denom;
        for (unsigned c = 0; c < 4; c++) {
            pB[c] = clipA[c] + tB * (clipB[c] - clipA[c]);
        }
    }
    if (pA[3] <= 1e-6f || pB[3] <= 1e-6f) {
        return false;
    }
    float sxA = (pA[0] / pA[3]) * vw * 0.5f;
    float syA = (pA[1] / pA[3]) * vh * 0.5f;
    float sxB = (pB[0] / pB[3]) * vw * 0.5f;
    float syB = (pB[1] / pB[3]) * vh * 0.5f;
    float dx = sxB - sxA;
    float dy = syB - syA;
    float len = hypotf(dx, dy);
    if (len < 1e-6f) {
        return false;
    }
    float nx = -dy / len;
    float ny = dx / len;
    unit_ndc_perp[0] = nx * (2.0f / vw);
    unit_ndc_perp[1] = ny * (2.0f / vh);
    if (outA) {
        memcpy(outA, pA, sizeof(pA));
    }
    if (outB) {
        memcpy(outB, pB, sizeof(pB));
    }
    if (out_tA) {
        *out_tA = tA;
    }
    if (out_tB) {
        *out_tB = tB;
    }
    return true;
}

/* All 16 OpenGL ES 1.1 color logic operations on a single UNORM8 channel. */
static inline uint8_t gles_angle_logic_op_byte(GLenum op, uint8_t s, uint8_t d)
{
    switch (op) {
    case GL_CLEAR:         return 0x00u;
    case GL_AND:           return (uint8_t)(s & d);
    case GL_AND_REVERSE:   return (uint8_t)(s & ~d);
    case GL_COPY:          return s;
    case GL_AND_INVERTED:  return (uint8_t)(~s & d);
    case GL_NOOP:          return d;
    case GL_XOR:           return (uint8_t)(s ^ d);
    case GL_OR:            return (uint8_t)(s | d);
    case GL_NOR:           return (uint8_t)~(s | d);
    case GL_EQUIV:         return (uint8_t)~(s ^ d);
    case GL_INVERT:        return (uint8_t)~d;
    case GL_OR_REVERSE:    return (uint8_t)(s | ~d);
    case GL_COPY_INVERTED: return (uint8_t)~s;
    case GL_OR_INVERTED:   return (uint8_t)(~s | d);
    case GL_NAND:          return (uint8_t)~(s & d);
    case GL_SET:           return 0xffu;
    default:               return s;
    }
}

/* Apply a color logic op in-place to `dst` (RGBA8, `npixels` pixels).
 * `pass1` was cleared to 0x00000000 and `pass2` to 0xffffffff before drawing
 * the same primitive; any pixel where pass1 == 0 && pass2 == 0xffffffff was
 * uncovered (missed geometry or failed scissor/alpha/depth/stencil) and keeps
 * `dst` unchanged. Covered pixels take `src = pass2` and honor `color_mask`. */
static void gles_angle_logic_op_apply(GLenum op, uint8_t *dst,
                                      const uint8_t *pass1,
                                      const uint8_t *pass2,
                                      size_t npixels,
                                      const GLboolean color_mask[4])
{
    for (size_t p = 0; p < npixels; p++) {
        uint32_t p1, p2;
        memcpy(&p1, pass1 + p * 4, 4);
        memcpy(&p2, pass2 + p * 4, 4);
        if (p1 == 0x00000000u && p2 == 0xffffffffu) {
            continue;
        }
        uint8_t *d = dst + p * 4;
        const uint8_t *s = pass2 + p * 4;
        for (unsigned c = 0; c < 4; c++) {
            if (color_mask[c]) {
                d[c] = gles_angle_logic_op_byte(op, s[c], d[c]);
            }
        }
    }
}

/* Wrap an ES 2.0 vertex shader so a shadow wide-line program can apply a
 * per-vertex clip-space NDC offset without touching the guest's shader logic. */
static char *gles_angle_line_vertex_glsl(const char *source)
{
    size_t offset = 0;
    const char *p = source;
    while (*p) {
        const char *end = strchr(p, '\n');
        end = end ? end + 1 : p + strlen(p);
        const char *t = p;
        while (t < end && (*t == ' ' || *t == '\t')) {
            t++;
        }
        if (!strncmp(t, "#version", 8) || !strncmp(t, "#extension", 10)) {
            offset = (size_t)(end - source);
        }
        p = end;
    }
    GString *s = g_string_new_len(source, offset);
    g_string_append(s,
                    "#define main qemu_line_vertex_main\n"
                    "attribute highp vec2 qemu_line_offset;\n");
    g_string_append(s, source + offset);
    g_string_append(s,
                    "\n#undef main\n"
                    "void main(){\n"
                    "qemu_line_vertex_main();\n"
                    "gl_Position.xy+=qemu_line_offset*gl_Position.w;\n"
                    "}\n");
    return g_string_free(s, false);
}

#ifdef GLES_ANGLE_FUNCTIONS

typedef struct {
    GLuint prog;
    GLint offset_loc;
} GLESAngleLineProg;

static float gles_angle_read_comp(const uint8_t *p, GLenum type, unsigned c,
                                  bool normalized)
{
    switch (type) {
    case GL_FLOAT: {
        float v;
        memcpy(&v, p + (size_t)c * 4, 4);
        return v;
    }
    case GL_UNSIGNED_BYTE:
        return normalized ? p[c] / 255.0f : (float)p[c];
    case GL_BYTE: {
        int8_t v = (int8_t)p[c];
        return normalized ? (2.0f * v + 1.0f) / 255.0f : (float)v;
    }
    case GL_SHORT: {
        int16_t v;
        memcpy(&v, p + (size_t)c * 2, 2);
        return normalized ? (2.0f * v + 1.0f) / 65535.0f : (float)v;
    }
    case GL_UNSIGNED_SHORT: {
        uint16_t v;
        memcpy(&v, p + (size_t)c * 2, 2);
        return normalized ? v / 65535.0f : (float)v;
    }
    case 0x140C /* GL_FIXED */: {
        int32_t v;
        memcpy(&v, p + (size_t)c * 4, 4);
        return v / 65536.0f;
    }
    default:
        return 0.0f;
    }
}

static size_t gles_angle_gl_type_bytes(GLenum type)
{
    switch (type) {
    case GL_BYTE:
    case GL_UNSIGNED_BYTE:
        return 1;
    case GL_SHORT:
    case GL_UNSIGNED_SHORT:
        return 2;
    case GL_FLOAT:
    case 0x140C /* GL_FIXED */:
    case GL_INT:
    case GL_UNSIGNED_INT:
        return 4;
    default:
        return 0;
    }
}

static uint32_t gles_angle_read_index(const void *indices, GLenum type,
                                      uint32_t pos)
{
    const uint8_t *b = indices;
    switch (type) {
    case GL_UNSIGNED_BYTE:
        return b[pos];
    case GL_UNSIGNED_SHORT: {
        uint16_t v;
        memcpy(&v, b + (size_t)pos * 2, 2);
        return v;
    }
    case GL_UNSIGNED_INT: {
        uint32_t v;
        memcpy(&v, b + (size_t)pos * 4, 4);
        return v;
    }
    default:
        return 0;
    }
}

static GLfloat gles_angle_host_max_line_width(void)
{
    if (!angle_current) {
        return 1.0f;
    }
    if (angle_current->host_max_line_width <= 0.0f) {
        GLfloat r[2] = {1.0f, 1.0f};
        (*gles_angle_fn_glGetFloatv)(GL_ALIASED_LINE_WIDTH_RANGE, r);
        angle_current->host_max_line_width = r[1] > 0.0f ? r[1] : 1.0f;
    }
    return angle_current->host_max_line_width;
}

static bool gles_angle_has_native_logic_op(void)
{
    if (!angle_current) {
        return true;
    }
    if (angle_current->has_native_logic_op < 0) {
        const char *ext = (const char *)(*gles_angle_fn_glGetString)(GL_EXTENSIONS);
        bool has = ext && (strstr(ext, "GL_ANGLE_logic_op") != NULL ||
                           strstr(ext, "GL_EXT_shader_framebuffer_fetch") != NULL);
        angle_current->has_native_logic_op = has ? 1 : 0;
    }
    return angle_current->has_native_logic_op != 0;
}

static void gles_angle_line_prog_invalidate(GLuint orig_prog)
{
    if (angle_current && angle_current->line_progs && orig_prog) {
        GLESAngleLineProg *lp = g_hash_table_lookup(
            angle_current->line_progs, GUINT_TO_POINTER(orig_prog));
        if (lp && lp->prog) {
            (*gles_angle_fn_glDeleteProgram)(lp->prog);
            lp->prog = 0;
        }
        g_hash_table_remove(angle_current->line_progs,
                            GUINT_TO_POINTER(orig_prog));
    }
}

static void gles_angle_draw_cleanup(CGLContextObj c)
{
    bool is_cur = (angle_current == c);
    if (c->line_progs) {
        if (is_cur) {
            GHashTableIter it;
            gpointer v;
            g_hash_table_iter_init(&it, c->line_progs);
            while (g_hash_table_iter_next(&it, NULL, &v)) {
                GLESAngleLineProg *lp = v;
                if (lp->prog) {
                    (*gles_angle_fn_glDeleteProgram)(lp->prog);
                    lp->prog = 0;
                }
            }
        }
        g_hash_table_destroy(c->line_progs);
        c->line_progs = NULL;
    }
    if (c->line_tf_buf) {
        if (is_cur) {
            (*gles_angle_fn_glDeleteBuffers)(1, &c->line_tf_buf);
        }
        c->line_tf_buf = 0;
        c->line_tf_bytes = 0;
    }
    if (c->logic_tex) {
        if (is_cur) {
            (*gles_angle_fn_glDeleteTextures)(1, &c->logic_tex);
        }
        c->logic_tex = 0;
    }
}

/* Forward declaration: inner draw (with rect-texture handling, no logic-op wrapper). */
static void gles_angle_draw_inner(bool elements, GLenum mode, GLint first,
                                  GLsizei count, GLenum itype,
                                  const void *indices);

/* Expand ES 1.1 GL_LINES / GL_LINE_STRIP / GL_LINE_LOOP into screen-space
 * triangle quads (with optional feathered edge strips for GL_LINE_SMOOTH). */
static bool gles_angle_draw_lines_es1(bool elements, GLenum mode, GLint first,
                                      GLsizei count, GLenum itype,
                                      const void *indices)
{
    if (!angle_current || angle_current->es2 || count <= 0 ||
        !angle_current->es1_vertex.enabled || !angle_current->es1_vertex.ptr) {
        return false;
    }
    uint32_t nseg = gles_angle_line_segments(mode, (uint32_t)count);
    if (!nseg) {
        return true;
    }
    GLint vp[4] = {0};
    (*gles_angle_fn_glGetIntegerv)(GL_VIEWPORT, vp);
    if (vp[2] <= 0 || vp[3] <= 0) {
        return true;
    }

    GLfloat mv[16], proj[16], proj_inv[16], mv_invtr[9];
    (*gles_angle_fn_glGetFloatv)(GL_MODELVIEW_MATRIX, mv);
    (*gles_angle_fn_glGetFloatv)(GL_PROJECTION_MATRIX, proj);

    bool lighting = (*gles_angle_fn_glIsEnabled)(GL_LIGHTING) != 0;
    bool color_mat = lighting && (*gles_angle_fn_glIsEnabled)(GL_COLOR_MATERIAL) != 0;
    bool fog = (*gles_angle_fn_glIsEnabled)(GL_FOG) != 0;
    bool blend = (*gles_angle_fn_glIsEnabled)(GL_BLEND) != 0;
    bool clip_any = false;
    for (unsigned cp = 0; cp < 6; cp++) {
        if ((*gles_angle_fn_glIsEnabled)(GL_CLIP_PLANE0 + cp)) {
            clip_any = true;
            break;
        }
    }
    bool need_eye = lighting || fog || clip_any;
    bool use_proj = need_eye && gles_angle_invert4x4(proj, proj_inv);
    if (lighting) {
        gles_angle_mat3_invtr(mv, mv_invtr);
    }

    bool smooth = angle_current->line_smooth && blend && (!lighting || color_mat);
    float width = angle_current->line_width;
    if (smooth) {
        if (width < 0.1f) {
            width = 0.1f;
        }
        if (width > GLES_ANGLE_MAX_LINE_WIDTH) {
            width = GLES_ANGLE_MAX_LINE_WIDTH;
        }
    } else {
        if (width < 1.0f) {
            width = 1.0f;
        }
        if (width > GLES_ANGLE_MAX_LINE_WIDTH) {
            width = GLES_ANGLE_MAX_LINE_WIDTH;
        }
    }

    /* Strips across the line cross-section:
     * - aliased: 1 solid quad [-hw, +hw]
     * - smooth, w > 1: 3 strips [-(hw+0.5), -(hw-0.5)], [-(hw-0.5), +(hw-0.5)], [+(hw-0.5), +(hw+0.5)]
     * - smooth, w <= 1: 2 strips [-1.0, 0.0], [0.0, +1.0] with center alpha scaled by w */
    struct {
        float off0, a0, off1, a1;
    } strips[3];
    unsigned nstrips = 1;
    if (!smooth) {
        float hw = 0.5f * width;
        strips[0].off0 = -hw; strips[0].a0 = 1.0f;
        strips[0].off1 =  hw; strips[0].a1 = 1.0f;
    } else if (width > 1.0f) {
        float hw = 0.5f * width;
        float inner = hw - 0.5f;
        float outer = hw + 0.5f;
        nstrips = 3;
        strips[0].off0 = -outer; strips[0].a0 = 0.0f; strips[0].off1 = -inner; strips[0].a1 = 1.0f;
        strips[1].off0 = -inner; strips[1].a0 = 1.0f; strips[1].off1 =  inner; strips[1].a1 = 1.0f;
        strips[2].off0 =  inner; strips[2].a0 = 1.0f; strips[2].off1 =  outer; strips[2].a1 = 0.0f;
    } else {
        nstrips = 2;
        strips[0].off0 = -1.0f; strips[0].a0 = 0.0f;  strips[0].off1 = 0.0f; strips[0].a1 = width;
        strips[1].off0 =  0.0f; strips[1].a0 = width; strips[1].off1 = 1.0f; strips[1].a1 = 0.0f;
    }

    bool has_color = (angle_current->es1_color.enabled && angle_current->es1_color.ptr) || smooth;
    bool has_normal = lighting && angle_current->es1_normal.enabled && angle_current->es1_normal.ptr;
    unsigned tex_mask = 0;
    for (unsigned u = 0; u < GLES_ANGLE_ES1_TEX_UNITS; u++) {
        if (angle_current->es1_tex[u].enabled && angle_current->es1_tex[u].ptr) {
            tex_mask |= 1u << u;
        }
    }

    uint64_t max_verts = (uint64_t)nseg * nstrips * 6;
    if (max_verts > 1u << 20) {
        return false;
    }
    g_autofree float *out_pos = g_try_malloc((size_t)max_verts * 4 * sizeof(float));
    g_autofree float *out_col = has_color ? g_try_malloc((size_t)max_verts * 4 * sizeof(float)) : NULL;
    g_autofree float *out_nrm = has_normal ? g_try_malloc((size_t)max_verts * 3 * sizeof(float)) : NULL;
    float *out_tex[GLES_ANGLE_ES1_TEX_UNITS] = {NULL};
    bool alloc_ok = out_pos && (!has_color || out_col) && (!has_normal || out_nrm);
    for (unsigned u = 0; u < GLES_ANGLE_ES1_TEX_UNITS && alloc_ok; u++) {
        if (tex_mask & (1u << u)) {
            out_tex[u] = g_try_malloc((size_t)max_verts * 4 * sizeof(float));
            if (!out_tex[u]) {
                alloc_ok = false;
            }
        }
    }
    if (!alloc_ok) {
        for (unsigned u = 0; u < GLES_ANGLE_ES1_TEX_UNITS; u++) {
            g_free(out_tex[u]);
        }
        return false;
    }

    GLfloat cur_color[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    if (smooth && !(angle_current->es1_color.enabled && angle_current->es1_color.ptr)) {
        (*gles_angle_fn_glGetFloatv)(GL_CURRENT_COLOR, cur_color);
    }

    const GLESAngleArray *va = &angle_current->es1_vertex;
    const GLESAngleArray *ca = &angle_current->es1_color;
    const GLESAngleArray *na = &angle_current->es1_normal;
    size_t v_stride = va->stride ? (size_t)va->stride : (size_t)va->size * gles_angle_gl_type_bytes(va->type);
    size_t c_stride = ca->stride ? (size_t)ca->stride : (size_t)ca->size * gles_angle_gl_type_bytes(ca->type);
    size_t n_stride = na->stride ? (size_t)na->stride : (size_t)3 * gles_angle_gl_type_bytes(na->type);
    size_t t_stride[GLES_ANGLE_ES1_TEX_UNITS] = {0};
    for (unsigned u = 0; u < GLES_ANGLE_ES1_TEX_UNITS; u++) {
        if (tex_mask & (1u << u)) {
            const GLESAngleArray *ta = &angle_current->es1_tex[u];
            t_stride[u] = ta->stride ? (size_t)ta->stride : (size_t)ta->size * gles_angle_gl_type_bytes(ta->type);
        }
    }

    uint32_t nv = 0;
    for (uint32_t seg = 0; seg < nseg; seg++) {
        uint32_t raw0, raw1;
        gles_angle_line_segment_indices(mode, (uint32_t)count, seg, &raw0, &raw1);
        uint32_t idx0 = elements ? gles_angle_read_index(indices, itype, raw0) : (uint32_t)first + raw0;
        uint32_t idx1 = elements ? gles_angle_read_index(indices, itype, raw1) : (uint32_t)first + raw1;

        float objA[4] = {0, 0, 0, 1}, objB[4] = {0, 0, 0, 1};
        const uint8_t *vpA = (const uint8_t *)va->ptr + (size_t)idx0 * v_stride;
        const uint8_t *vpB = (const uint8_t *)va->ptr + (size_t)idx1 * v_stride;
        for (GLint c = 0; c < va->size && c < 4; c++) {
            objA[c] = gles_angle_read_comp(vpA, va->type, (unsigned)c, false);
            objB[c] = gles_angle_read_comp(vpB, va->type, (unsigned)c, false);
        }
        float eyeA[4], eyeB[4], clipA[4], clipB[4];
        gles_angle_mat4_mul_vec4(mv, objA, eyeA);
        gles_angle_mat4_mul_vec4(mv, objB, eyeB);
        gles_angle_mat4_mul_vec4(proj, eyeA, clipA);
        gles_angle_mat4_mul_vec4(proj, eyeB, clipB);

        float pA[4], pB[4], tA = 0.0f, tB = 1.0f, perp[2];
        if (!gles_angle_line_quad_clip(clipA, clipB, (float)vp[2], (float)vp[3],
                                       pA, pB, &tA, &tB, perp)) {
            continue;
        }

        float colA[4] = {1, 1, 1, 1}, colB[4] = {1, 1, 1, 1};
        if (has_color) {
            if (ca->enabled && ca->ptr) {
                const uint8_t *cpA = (const uint8_t *)ca->ptr + (size_t)idx0 * c_stride;
                const uint8_t *cpB = (const uint8_t *)ca->ptr + (size_t)idx1 * c_stride;
                bool norm = ca->type != GL_FLOAT && ca->type != 0x140C;
                float rawCA[4] = {0, 0, 0, 1}, rawCB[4] = {0, 0, 0, 1};
                for (GLint c = 0; c < ca->size && c < 4; c++) {
                    rawCA[c] = gles_angle_read_comp(cpA, ca->type, (unsigned)c, norm);
                    rawCB[c] = gles_angle_read_comp(cpB, ca->type, (unsigned)c, norm);
                }
                for (unsigned c = 0; c < 4; c++) {
                    colA[c] = rawCA[c] + tA * (rawCB[c] - rawCA[c]);
                    colB[c] = rawCA[c] + tB * (rawCB[c] - rawCA[c]);
                }
            } else {
                memcpy(colA, cur_color, sizeof(colA));
                memcpy(colB, cur_color, sizeof(colB));
            }
        }

        float nrmA[3] = {0, 0, 1}, nrmB[3] = {0, 0, 1};
        if (has_normal) {
            const uint8_t *npA = (const uint8_t *)na->ptr + (size_t)idx0 * n_stride;
            const uint8_t *npB = (const uint8_t *)na->ptr + (size_t)idx1 * n_stride;
            bool norm = na->type != GL_FLOAT && na->type != 0x140C;
            float rnA[3], rnB[3], enA[3], enB[3];
            for (unsigned c = 0; c < 3; c++) {
                rnA[c] = gles_angle_read_comp(npA, na->type, c, norm);
                rnB[c] = gles_angle_read_comp(npB, na->type, c, norm);
            }
            for (unsigned r = 0; r < 3; r++) {
                enA[r] = mv_invtr[r * 3] * rnA[0] + mv_invtr[r * 3 + 1] * rnA[1] + mv_invtr[r * 3 + 2] * rnA[2];
                enB[r] = mv_invtr[r * 3] * rnB[0] + mv_invtr[r * 3 + 1] * rnB[1] + mv_invtr[r * 3 + 2] * rnB[2];
            }
            for (unsigned c = 0; c < 3; c++) {
                nrmA[c] = enA[c] + tA * (enB[c] - enA[c]);
                nrmB[c] = enA[c] + tB * (enB[c] - enA[c]);
            }
        }

        float tcA[GLES_ANGLE_ES1_TEX_UNITS][4], tcB[GLES_ANGLE_ES1_TEX_UNITS][4];
        for (unsigned u = 0; u < GLES_ANGLE_ES1_TEX_UNITS; u++) {
            if (!(tex_mask & (1u << u))) {
                continue;
            }
            const GLESAngleArray *ta = &angle_current->es1_tex[u];
            const uint8_t *tpA = (const uint8_t *)ta->ptr + (size_t)idx0 * t_stride[u];
            const uint8_t *tpB = (const uint8_t *)ta->ptr + (size_t)idx1 * t_stride[u];
            float rtA[4] = {0, 0, 0, 1}, rtB[4] = {0, 0, 0, 1};
            for (GLint c = 0; c < ta->size && c < 4; c++) {
                rtA[c] = gles_angle_read_comp(tpA, ta->type, (unsigned)c, false);
                rtB[c] = gles_angle_read_comp(tpB, ta->type, (unsigned)c, false);
            }
            for (unsigned c = 0; c < 4; c++) {
                tcA[u][c] = rtA[c] + tA * (rtB[c] - rtA[c]);
                tcB[u][c] = rtA[c] + tB * (rtB[c] - rtA[c]);
            }
        }

        for (unsigned s = 0; s < nstrips; s++) {
            float corners[4][4];
            float ox0 = perp[0] * strips[s].off0, oy0 = perp[1] * strips[s].off0;
            float ox1 = perp[0] * strips[s].off1, oy1 = perp[1] * strips[s].off1;
            float c0[4] = {pA[0] + ox0 * pA[3], pA[1] + oy0 * pA[3], pA[2], pA[3]};
            float c1[4] = {pA[0] + ox1 * pA[3], pA[1] + oy1 * pA[3], pA[2], pA[3]};
            float c2[4] = {pB[0] + ox0 * pB[3], pB[1] + oy0 * pB[3], pB[2], pB[3]};
            float c3[4] = {pB[0] + ox1 * pB[3], pB[1] + oy1 * pB[3], pB[2], pB[3]};
            if (use_proj) {
                gles_angle_mat4_mul_vec4(proj_inv, c0, corners[0]);
                gles_angle_mat4_mul_vec4(proj_inv, c1, corners[1]);
                gles_angle_mat4_mul_vec4(proj_inv, c2, corners[2]);
                gles_angle_mat4_mul_vec4(proj_inv, c3, corners[3]);
            } else {
                memcpy(corners[0], c0, sizeof(c0));
                memcpy(corners[1], c1, sizeof(c1));
                memcpy(corners[2], c2, sizeof(c2));
                memcpy(corners[3], c3, sizeof(c3));
            }
            /* Winding (A0, A1, B0), (A1, B1, B0): B is last in both triangles,
             * preserving OpenGL's GL_FLAT provoking-vertex rule for lines. */
            static const unsigned tri_idx[6] = {0, 1, 2, 1, 3, 2};
            const float a_scale[4] = {strips[s].a0, strips[s].a1, strips[s].a0, strips[s].a1};
            for (unsigned k = 0; k < 6; k++) {
                unsigned ci = tri_idx[k];
                bool isB = ci >= 2;
                memcpy(out_pos + (size_t)nv * 4, corners[ci], 4 * sizeof(float));
                if (has_color) {
                    const float *src_c = isB ? colB : colA;
                    float *dst_c = out_col + (size_t)nv * 4;
                    dst_c[0] = src_c[0];
                    dst_c[1] = src_c[1];
                    dst_c[2] = src_c[2];
                    dst_c[3] = src_c[3] * a_scale[ci];
                }
                if (has_normal) {
                    memcpy(out_nrm + (size_t)nv * 3, isB ? nrmB : nrmA, 3 * sizeof(float));
                }
                for (unsigned u = 0; u < GLES_ANGLE_ES1_TEX_UNITS; u++) {
                    if (tex_mask & (1u << u)) {
                        memcpy(out_tex[u] + (size_t)nv * 4, isB ? tcB[u] : tcA[u], 4 * sizeof(float));
                    }
                }
                nv++;
            }
        }
    }

    if (nv > 0) {
        GLboolean was_cull = (*gles_angle_fn_glIsEnabled)(GL_CULL_FACE);
        GLboolean was_poly_off = (*gles_angle_fn_glIsEnabled)(GL_POLYGON_OFFSET_FILL);
        GLint saved_mm = GL_MODELVIEW;
        GLfloat saved_nrm[3] = {0, 0, 1};
        (*gles_angle_fn_glGetIntegerv)(GL_MATRIX_MODE, &saved_mm);
        if (was_cull) {
            (*gles_angle_fn_glDisable)(GL_CULL_FACE);
        }
        if (was_poly_off) {
            (*gles_angle_fn_glDisable)(GL_POLYGON_OFFSET_FILL);
        }
        if (lighting && !has_normal) {
            (*gles_angle_fn_glGetFloatv)(GL_CURRENT_NORMAL, saved_nrm);
            float en[3];
            for (unsigned r = 0; r < 3; r++) {
                en[r] = mv_invtr[r * 3] * saved_nrm[0] +
                        mv_invtr[r * 3 + 1] * saved_nrm[1] +
                        mv_invtr[r * 3 + 2] * saved_nrm[2];
            }
            (*gles_angle_fn_glNormal3f)(en[0], en[1], en[2]);
        }

        (*gles_angle_fn_glMatrixMode)(GL_MODELVIEW);
        (*gles_angle_fn_glPushMatrix)();
        (*gles_angle_fn_glLoadIdentity)();
        if (!use_proj) {
            (*gles_angle_fn_glMatrixMode)(GL_PROJECTION);
            (*gles_angle_fn_glPushMatrix)();
            (*gles_angle_fn_glLoadIdentity)();
        }

        (*gles_angle_fn_glVertexPointer)(4, GL_FLOAT, 0, out_pos);
        if (has_color) {
            if (!ca->enabled) {
                (*gles_angle_fn_glEnableClientState)(GL_COLOR_ARRAY);
            }
            (*gles_angle_fn_glColorPointer)(4, GL_FLOAT, 0, out_col);
        }
        if (has_normal) {
            (*gles_angle_fn_glNormalPointer)(GL_FLOAT, 0, out_nrm);
        }
        for (unsigned u = 0; u < GLES_ANGLE_ES1_TEX_UNITS; u++) {
            if (tex_mask & (1u << u)) {
                (*gles_angle_fn_glClientActiveTexture)(GL_TEXTURE0 + u);
                (*gles_angle_fn_glTexCoordPointer)(4, GL_FLOAT, 0, out_tex[u]);
            }
        }
        if (tex_mask) {
            (*gles_angle_fn_glClientActiveTexture)(GL_TEXTURE0 + angle_current->es1_client_unit);
        }

        {
            GLint old_r[8];
            GLboolean on_r[8];
            GLfloat m_r[8][16];
            unsigned swapped = gles_angle_rect_draw_begin(old_r, on_r, m_r);
            (*gles_angle_fn_glDrawArrays)(GL_TRIANGLES, 0, (GLsizei)nv);
            gles_angle_rect_draw_end(swapped, old_r, on_r, m_r);
        }

        /* Restore guest client arrays and matrices. */
        (*gles_angle_fn_glVertexPointer)(va->size, va->type, va->stride, va->ptr);
        if (has_color) {
            if (ca->enabled) {
                (*gles_angle_fn_glColorPointer)(ca->size, ca->type, ca->stride, ca->ptr);
            } else {
                (*gles_angle_fn_glDisableClientState)(GL_COLOR_ARRAY);
            }
        }
        if (has_normal) {
            (*gles_angle_fn_glNormalPointer)(na->type, na->stride, na->ptr);
        }
        for (unsigned u = 0; u < GLES_ANGLE_ES1_TEX_UNITS; u++) {
            if (tex_mask & (1u << u)) {
                const GLESAngleArray *ta = &angle_current->es1_tex[u];
                (*gles_angle_fn_glClientActiveTexture)(GL_TEXTURE0 + u);
                (*gles_angle_fn_glTexCoordPointer)(ta->size, ta->type, ta->stride, ta->ptr);
            }
        }
        if (tex_mask) {
            (*gles_angle_fn_glClientActiveTexture)(GL_TEXTURE0 + angle_current->es1_client_unit);
        }
        if (!use_proj) {
            (*gles_angle_fn_glMatrixMode)(GL_PROJECTION);
            (*gles_angle_fn_glPopMatrix)();
        }
        (*gles_angle_fn_glMatrixMode)(GL_MODELVIEW);
        (*gles_angle_fn_glPopMatrix)();
        (*gles_angle_fn_glMatrixMode)(saved_mm);
        if (lighting && !has_normal) {
            (*gles_angle_fn_glNormal3f)(saved_nrm[0], saved_nrm[1], saved_nrm[2]);
        }
        if (was_cull) {
            (*gles_angle_fn_glEnable)(GL_CULL_FACE);
        }
        if (was_poly_off) {
            (*gles_angle_fn_glEnable)(GL_POLYGON_OFFSET_FILL);
        }
    }

    for (unsigned u = 0; u < GLES_ANGLE_ES1_TEX_UNITS; u++) {
        g_free(out_tex[u]);
    }
    return true;
}

static GLESAngleLineProg *gles_angle_line_prog_get(GLuint orig_prog)
{
    if (!angle_current->line_progs) {
        angle_current->line_progs = g_hash_table_new_full(
            g_direct_hash, g_direct_equal, NULL, g_free);
    }
    GLESAngleLineProg *cached = g_hash_table_lookup(
        angle_current->line_progs, GUINT_TO_POINTER(orig_prog));
    if (cached) {
        return cached->prog ? cached : NULL;
    }

    GLESAngleLineProg *entry = g_new0(GLESAngleLineProg, 1);
    entry->offset_loc = -1;

    GLuint shaders[8] = {0};
    GLsizei scount = 0;
    (*gles_angle_fn_glGetAttachedShaders)(orig_prog, 8, &scount, shaders);
    GLuint vs = 0, fs = 0;
    for (GLsizei i = 0; i < scount; i++) {
        GLint stype = 0;
        (*gles_angle_fn_glGetShaderiv)(shaders[i], GL_SHADER_TYPE, &stype);
        if (stype == GL_VERTEX_SHADER) {
            vs = shaders[i];
        } else if (stype == GL_FRAGMENT_SHADER) {
            fs = shaders[i];
        }
    }
    if (!vs || !fs) {
        g_hash_table_insert(angle_current->line_progs,
                            GUINT_TO_POINTER(orig_prog), entry);
        return NULL;
    }

    GLint vlen = 0;
    (*gles_angle_fn_glGetShaderiv)(vs, GL_SHADER_SOURCE_LENGTH, &vlen);
    if (vlen <= 0 || vlen > 262144) {
        g_hash_table_insert(angle_current->line_progs,
                            GUINT_TO_POINTER(orig_prog), entry);
        return NULL;
    }
    g_autofree char *vsrc = g_malloc0((size_t)vlen + 1);
    (*gles_angle_fn_glGetShaderSource)(vs, vlen, NULL, vsrc);
    g_autofree char *wrapped = gles_angle_line_vertex_glsl(vsrc);
    const char *wp = wrapped;

    GLuint lvs = (*gles_angle_fn_glCreateShader)(GL_VERTEX_SHADER);
    (*gles_angle_fn_glShaderSource)(lvs, 1, &wp, NULL);
    (*gles_angle_fn_glCompileShader)(lvs);
    GLint ok = 0;
    (*gles_angle_fn_glGetShaderiv)(lvs, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        (*gles_angle_fn_glDeleteShader)(lvs);
        g_hash_table_insert(angle_current->line_progs,
                            GUINT_TO_POINTER(orig_prog), entry);
        return NULL;
    }

    GLuint lprog = (*gles_angle_fn_glCreateProgram)();
    (*gles_angle_fn_glAttachShader)(lprog, lvs);
    (*gles_angle_fn_glAttachShader)(lprog, fs);

    GLint acount = 0;
    (*gles_angle_fn_glGetProgramiv)(orig_prog, GL_ACTIVE_ATTRIBUTES, &acount);
    uint32_t used_mask = 0;
    for (GLint i = 0; i < acount; i++) {
        char name[256] = "";
        GLsizei len = 0;
        GLint size = 0;
        GLenum type = 0;
        (*gles_angle_fn_glGetActiveAttrib)(orig_prog, (GLuint)i, sizeof(name),
                                           &len, &size, &type, name);
        GLint loc = (*gles_angle_fn_glGetAttribLocation)(orig_prog, name);
        if (loc >= 0 && loc < 16) {
            (*gles_angle_fn_glBindAttribLocation)(lprog, (GLuint)loc, name);
            unsigned slots = (type == GL_FLOAT_MAT4 ? 4u :
                              type == GL_FLOAT_MAT3 ? 3u :
                              type == GL_FLOAT_MAT2 ? 2u : 1u) * (unsigned)MAX(size, 1);
            for (unsigned s = 0; s < slots && (unsigned)loc + s < 16; s++) {
                used_mask |= 1u << ((unsigned)loc + s);
            }
        }
    }
    GLint free_loc = -1;
    for (unsigned k = 0; k < 16; k++) {
        if (!(used_mask & (1u << k))) {
            free_loc = (GLint)k;
            break;
        }
    }
    if (free_loc < 0) {
        (*gles_angle_fn_glDeleteProgram)(lprog);
        (*gles_angle_fn_glDeleteShader)(lvs);
        g_hash_table_insert(angle_current->line_progs,
                            GUINT_TO_POINTER(orig_prog), entry);
        return NULL;
    }

    (*gles_angle_fn_glBindAttribLocation)(lprog, (GLuint)free_loc, "qemu_line_offset");
    const char *vary = "gl_Position";
    (*gles_angle_fn_glTransformFeedbackVaryings)(lprog, 1, &vary, GL_INTERLEAVED_ATTRIBS);
    (*gles_angle_fn_glLinkProgram)(lprog);
    (*gles_angle_fn_glDeleteShader)(lvs);

    ok = 0;
    (*gles_angle_fn_glGetProgramiv)(lprog, GL_LINK_STATUS, &ok);
    if (!ok) {
        (*gles_angle_fn_glDeleteProgram)(lprog);
        g_hash_table_insert(angle_current->line_progs,
                            GUINT_TO_POINTER(orig_prog), entry);
        return NULL;
    }
    entry->prog = lprog;
    entry->offset_loc = free_loc;
    g_hash_table_insert(angle_current->line_progs, GUINT_TO_POINTER(orig_prog), entry);
    return entry;
}

static void gles_angle_copy_uniforms(GLuint src_prog, GLuint dst_prog)
{
    GLint ucount = 0;
    (*gles_angle_fn_glGetProgramiv)(src_prog, GL_ACTIVE_UNIFORMS, &ucount);
    (*gles_angle_fn_glUseProgram)(dst_prog);
    for (GLint i = 0; i < ucount; i++) {
        char name[256] = "";
        GLsizei len = 0;
        GLint size = 0;
        GLenum type = 0;
        (*gles_angle_fn_glGetActiveUniform)(src_prog, (GLuint)i, sizeof(name),
                                            &len, &size, &type, name);
        if (size <= 0) {
            continue;
        }
        char base[256];
        strncpy(base, name, sizeof(base) - 1);
        base[sizeof(base) - 1] = '\0';
        char *bracket = strchr(base, '[');
        if (bracket) {
            *bracket = '\0';
        }
        for (GLint e = 0; e < size; e++) {
            char elem_name[280];
            if (size == 1 && !bracket) {
                snprintf(elem_name, sizeof(elem_name), "%s", base);
            } else {
                snprintf(elem_name, sizeof(elem_name), "%s[%d]", base, e);
            }
            GLint sloc = (*gles_angle_fn_glGetUniformLocation)(src_prog, elem_name);
            GLint dloc = (*gles_angle_fn_glGetUniformLocation)(dst_prog, elem_name);
            if (sloc < 0 || dloc < 0) {
                continue;
            }
            GLfloat fv[16] = {0};
            GLint iv[4] = {0};
            switch (type) {
            case GL_FLOAT:
                (*gles_angle_fn_glGetUniformfv)(src_prog, sloc, fv);
                (*gles_angle_fn_glUniform1fv)(dloc, 1, fv);
                break;
            case GL_FLOAT_VEC2:
                (*gles_angle_fn_glGetUniformfv)(src_prog, sloc, fv);
                (*gles_angle_fn_glUniform2fv)(dloc, 1, fv);
                break;
            case GL_FLOAT_VEC3:
                (*gles_angle_fn_glGetUniformfv)(src_prog, sloc, fv);
                (*gles_angle_fn_glUniform3fv)(dloc, 1, fv);
                break;
            case GL_FLOAT_VEC4:
                (*gles_angle_fn_glGetUniformfv)(src_prog, sloc, fv);
                (*gles_angle_fn_glUniform4fv)(dloc, 1, fv);
                break;
            case GL_FLOAT_MAT2:
                (*gles_angle_fn_glGetUniformfv)(src_prog, sloc, fv);
                (*gles_angle_fn_glUniformMatrix2fv)(dloc, 1, GL_FALSE, fv);
                break;
            case GL_FLOAT_MAT3:
                (*gles_angle_fn_glGetUniformfv)(src_prog, sloc, fv);
                (*gles_angle_fn_glUniformMatrix3fv)(dloc, 1, GL_FALSE, fv);
                break;
            case GL_FLOAT_MAT4:
                (*gles_angle_fn_glGetUniformfv)(src_prog, sloc, fv);
                (*gles_angle_fn_glUniformMatrix4fv)(dloc, 1, GL_FALSE, fv);
                break;
            case GL_INT:
            case GL_BOOL:
            case GL_SAMPLER_2D:
            case GL_SAMPLER_CUBE:
                (*gles_angle_fn_glGetUniformiv)(src_prog, sloc, iv);
                (*gles_angle_fn_glUniform1iv)(dloc, 1, iv);
                break;
            case GL_INT_VEC2:
            case GL_BOOL_VEC2:
                (*gles_angle_fn_glGetUniformiv)(src_prog, sloc, iv);
                (*gles_angle_fn_glUniform2iv)(dloc, 1, iv);
                break;
            case GL_INT_VEC3:
            case GL_BOOL_VEC3:
                (*gles_angle_fn_glGetUniformiv)(src_prog, sloc, iv);
                (*gles_angle_fn_glUniform3iv)(dloc, 1, iv);
                break;
            case GL_INT_VEC4:
            case GL_BOOL_VEC4:
                (*gles_angle_fn_glGetUniformiv)(src_prog, sloc, iv);
                (*gles_angle_fn_glUniform4iv)(dloc, 1, iv);
                break;
            default:
                break;
            }
        }
    }
}

/* Expand ES 2.0 GL_LINES / GL_LINE_STRIP / GL_LINE_LOOP into screen-space
 * quads via a lazy shadow program + ES 3.0 transform-feedback position capture. */
static bool gles_angle_draw_lines_es2(bool elements, GLenum mode, GLint first,
                                      GLsizei count, GLenum itype,
                                      const void *indices)
{
    if (!angle_current || !angle_current->es2 || !angle_current->es3 ||
        !angle_current->cur_program || count <= 0) {
        return false;
    }
    GLint array_buf = 0;
    (*gles_angle_fn_glGetIntegerv)(GL_ARRAY_BUFFER_BINDING, &array_buf);
    if (array_buf != 0) {
        return false;
    }
    uint32_t nseg = gles_angle_line_segments(mode, (uint32_t)count);
    if (!nseg) {
        return true;
    }
    GLint vp[4] = {0};
    (*gles_angle_fn_glGetIntegerv)(GL_VIEWPORT, vp);
    if (vp[2] <= 0 || vp[3] <= 0) {
        return true;
    }

    uint32_t capture_first = 0, capture_count = 0;
    if (!elements) {
        capture_first = (uint32_t)first;
        capture_count = (uint32_t)count;
    } else {
        uint32_t max_i = 0;
        for (uint32_t i = 0; i < (uint32_t)count; i++) {
            uint32_t idx = gles_angle_read_index(indices, itype, i);
            if (idx > max_i) {
                max_i = idx;
            }
        }
        capture_first = 0;
        capture_count = max_i + 1;
    }
    if (!capture_count || capture_count > 262144 || (uint64_t)nseg * 6 > 1u << 20) {
        return false;
    }

    GLuint orig_prog = angle_current->cur_program;
    GLESAngleLineProg *lp = gles_angle_line_prog_get(orig_prog);
    if (!lp) {
        return false;
    }

    size_t tf_bytes = (size_t)capture_count * 4 * sizeof(GLfloat);
    g_autofree GLfloat *positions = g_try_malloc(tf_bytes);
    if (!positions) {
        return false;
    }

    GLint saved_tf_gen = 0, saved_tf_idx = 0;
    GLint64 saved_tf_start = 0, saved_tf_size = 0;
    (*gles_angle_fn_glGetIntegerv)(GL_TRANSFORM_FEEDBACK_BUFFER_BINDING, &saved_tf_gen);
    (*gles_angle_fn_glGetIntegeri_v)(GL_TRANSFORM_FEEDBACK_BUFFER_BINDING, 0, &saved_tf_idx);
    if (saved_tf_idx) {
        (*gles_angle_fn_glGetInteger64i_v)(GL_TRANSFORM_FEEDBACK_BUFFER_START, 0, &saved_tf_start);
        (*gles_angle_fn_glGetInteger64i_v)(GL_TRANSFORM_FEEDBACK_BUFFER_SIZE, 0, &saved_tf_size);
    }

    if (!angle_current->line_tf_buf) {
        (*gles_angle_fn_glGenBuffers)(1, &angle_current->line_tf_buf);
    }
    if (tf_bytes > angle_current->line_tf_bytes) {
        (*gles_angle_fn_glBindBuffer)(GL_TRANSFORM_FEEDBACK_BUFFER, angle_current->line_tf_buf);
        (*gles_angle_fn_glBufferData)(GL_TRANSFORM_FEEDBACK_BUFFER, (GLsizeiptr)tf_bytes,
                                      NULL, GL_STREAM_READ);
        if ((*gles_angle_fn_glGetError)() != GL_NO_ERROR) {
            (*gles_angle_fn_glBindBuffer)(GL_TRANSFORM_FEEDBACK_BUFFER, (GLuint)saved_tf_gen);
            return false;
        }
        angle_current->line_tf_bytes = tf_bytes;
    }

    gles_angle_copy_uniforms(orig_prog, lp->prog);
    (*gles_angle_fn_glDisableVertexAttribArray)((GLuint)lp->offset_loc);
    (*gles_angle_fn_glVertexAttrib2f)((GLuint)lp->offset_loc, 0.0f, 0.0f);

    (*gles_angle_fn_glBindBufferBase)(GL_TRANSFORM_FEEDBACK_BUFFER, 0, angle_current->line_tf_buf);
    (*gles_angle_fn_glEnable)(GL_RASTERIZER_DISCARD);
    (*gles_angle_fn_glBeginTransformFeedback)(GL_POINTS);
    (*gles_angle_fn_glDrawArrays)(GL_POINTS, (GLint)capture_first, (GLsizei)capture_count);
    (*gles_angle_fn_glEndTransformFeedback)();
    (*gles_angle_fn_glDisable)(GL_RASTERIZER_DISCARD);

    void *mapped = (*gles_angle_fn_glMapBufferRange)(
        GL_TRANSFORM_FEEDBACK_BUFFER, 0, (GLsizeiptr)tf_bytes, GL_MAP_READ_BIT);
    bool tf_ok = mapped != NULL;
    if (mapped) {
        memcpy(positions, mapped, tf_bytes);
        (*gles_angle_fn_glUnmapBuffer)(GL_TRANSFORM_FEEDBACK_BUFFER);
    }
    if (saved_tf_idx && saved_tf_size > 0) {
        (*gles_angle_fn_glBindBufferRange)(GL_TRANSFORM_FEEDBACK_BUFFER, 0, (GLuint)saved_tf_idx,
                                           (GLintptr)saved_tf_start, (GLsizeiptr)saved_tf_size);
    } else {
        (*gles_angle_fn_glBindBufferBase)(GL_TRANSFORM_FEEDBACK_BUFFER, 0, (GLuint)saved_tf_idx);
    }
    (*gles_angle_fn_glBindBuffer)(GL_TRANSFORM_FEEDBACK_BUFFER, (GLuint)saved_tf_gen);
    if (!tf_ok) {
        (*gles_angle_fn_glUseProgram)(orig_prog);
        return false;
    }

    float width = angle_current->line_width;
    if (width < 1.0f) {
        width = 1.0f;
    }
    if (width > GLES_ANGLE_MAX_LINE_WIDTH) {
        width = GLES_ANGLE_MAX_LINE_WIDTH;
    }
    float hw = 0.5f * width;

    uint32_t max_verts = nseg * 6;
    g_autofree float *offsets = g_try_malloc((size_t)max_verts * 2 * sizeof(float));
    uint8_t *attr_bufs[16] = {NULL};
    size_t attr_esz[16] = {0}, attr_stride[16] = {0};
    bool ok = offsets != NULL;
    for (unsigned k = 0; k < 16 && ok; k++) {
        const GLESAngleArray *a = &angle_current->es2_attr[k];
        if (!a->enabled || !a->ptr || (GLint)k == lp->offset_loc) {
            continue;
        }
        size_t esz = (size_t)a->size * gles_angle_gl_type_bytes(a->type);
        if (!esz) {
            continue;
        }
        attr_esz[k] = esz;
        attr_stride[k] = a->stride ? (size_t)a->stride : esz;
        attr_bufs[k] = g_try_malloc((size_t)max_verts * esz);
        if (!attr_bufs[k]) {
            ok = false;
        }
    }
    if (!ok) {
        for (unsigned k = 0; k < 16; k++) {
            g_free(attr_bufs[k]);
        }
        (*gles_angle_fn_glUseProgram)(orig_prog);
        return false;
    }

    uint32_t nv = 0;
    for (uint32_t seg = 0; seg < nseg; seg++) {
        uint32_t raw0, raw1;
        gles_angle_line_segment_indices(mode, (uint32_t)count, seg, &raw0, &raw1);
        uint32_t idx0 = elements ? gles_angle_read_index(indices, itype, raw0) : (uint32_t)first + raw0;
        uint32_t idx1 = elements ? gles_angle_read_index(indices, itype, raw1) : (uint32_t)first + raw1;
        uint32_t p0 = idx0 - capture_first;
        uint32_t p1 = idx1 - capture_first;
        float perp[2];
        if (!gles_angle_line_quad_clip(positions + (size_t)p0 * 4,
                                       positions + (size_t)p1 * 4,
                                       (float)vp[2], (float)vp[3],
                                       NULL, NULL, NULL, NULL, perp)) {
            continue;
        }
        float ox = perp[0] * hw, oy = perp[1] * hw;
        const float corner_off[4][2] = {
            {-ox, -oy}, { ox,  oy}, {-ox, -oy}, { ox,  oy},
        };
        static const unsigned tri_idx[6] = {0, 1, 2, 1, 3, 2};
        for (unsigned m = 0; m < 6; m++) {
            unsigned ci = tri_idx[m];
            uint32_t src_idx = ci >= 2 ? idx1 : idx0;
            offsets[(size_t)nv * 2 + 0] = corner_off[ci][0];
            offsets[(size_t)nv * 2 + 1] = corner_off[ci][1];
            for (unsigned k = 0; k < 16; k++) {
                if (!attr_bufs[k]) {
                    continue;
                }
                const uint8_t *src = (const uint8_t *)angle_current->es2_attr[k].ptr +
                                     (size_t)src_idx * attr_stride[k];
                memcpy(attr_bufs[k] + (size_t)nv * attr_esz[k], src, attr_esz[k]);
            }
            nv++;
        }
    }

    if (nv > 0) {
        GLboolean was_cull = (*gles_angle_fn_glIsEnabled)(GL_CULL_FACE);
        GLboolean was_poly_off = (*gles_angle_fn_glIsEnabled)(GL_POLYGON_OFFSET_FILL);
        if (was_cull) {
            (*gles_angle_fn_glDisable)(GL_CULL_FACE);
        }
        if (was_poly_off) {
            (*gles_angle_fn_glDisable)(GL_POLYGON_OFFSET_FILL);
        }
        for (unsigned k = 0; k < 16; k++) {
            if (attr_bufs[k]) {
                const GLESAngleArray *a = &angle_current->es2_attr[k];
                (*gles_angle_fn_glVertexAttribPointer)(k, a->size, a->type,
                                                       a->normalized, 0, attr_bufs[k]);
            }
        }
        (*gles_angle_fn_glVertexAttribPointer)((GLuint)lp->offset_loc, 2, GL_FLOAT,
                                               GL_FALSE, 0, offsets);
        (*gles_angle_fn_glEnableVertexAttribArray)((GLuint)lp->offset_loc);

        (*gles_angle_fn_glDrawArrays)(GL_TRIANGLES, 0, (GLsizei)nv);

        (*gles_angle_fn_glDisableVertexAttribArray)((GLuint)lp->offset_loc);
        for (unsigned k = 0; k < 16; k++) {
            if (attr_bufs[k]) {
                const GLESAngleArray *a = &angle_current->es2_attr[k];
                (*gles_angle_fn_glVertexAttribPointer)(k, a->size, a->type,
                                                       a->normalized, a->stride, a->ptr);
            }
        }
        if (was_cull) {
            (*gles_angle_fn_glEnable)(GL_CULL_FACE);
        }
        if (was_poly_off) {
            (*gles_angle_fn_glEnable)(GL_POLYGON_OFFSET_FILL);
        }
    }

    (*gles_angle_fn_glUseProgram)(orig_prog);
    for (unsigned k = 0; k < 16; k++) {
        g_free(attr_bufs[k]);
    }
    return true;
}

/* Upload `rgba` (rw x rh) to the bound ES 1.1 renderbuffer/pbuffer at (rx, ry)
 * by drawing a single textured quad into [rx, ry, rx+rw, ry+rh]. */
static void gles_angle_es1_blit_rgba(GLint fb_w, GLint fb_h,
                                     GLint rx, GLint ry, GLint rw, GLint rh,
                                     const uint8_t *rgba)
{
    GLint vp[4], mm = GL_MODELVIEW, active = GL_TEXTURE0, tex0 = 0;
    GLint env_mode = GL_MODULATE;
    GLfloat tex_mat[16];
    GLboolean en_light = (*gles_angle_fn_glIsEnabled)(GL_LIGHTING);
    GLboolean en_fog = (*gles_angle_fn_glIsEnabled)(GL_FOG);
    GLboolean en_blend = (*gles_angle_fn_glIsEnabled)(GL_BLEND);
    GLboolean en_alpha = (*gles_angle_fn_glIsEnabled)(GL_ALPHA_TEST);
    GLboolean en_depth = (*gles_angle_fn_glIsEnabled)(GL_DEPTH_TEST);
    GLboolean en_stencil = (*gles_angle_fn_glIsEnabled)(GL_STENCIL_TEST);
    GLboolean en_cull = (*gles_angle_fn_glIsEnabled)(GL_CULL_FACE);
    GLboolean en_scissor = (*gles_angle_fn_glIsEnabled)(GL_SCISSOR_TEST);
    GLboolean en_poly = (*gles_angle_fn_glIsEnabled)(GL_POLYGON_OFFSET_FILL);
    GLboolean en_clip[6], en_tex[GLES_ANGLE_ES1_TEX_UNITS];
    GLboolean dmask = GL_TRUE;
    GLint smask = 0xff;
    GLfloat cur_col[4] = {1, 1, 1, 1};

    (*gles_angle_fn_glGetIntegerv)(GL_VIEWPORT, vp);
    (*gles_angle_fn_glGetIntegerv)(GL_MATRIX_MODE, &mm);
    (*gles_angle_fn_glGetIntegerv)(GL_ACTIVE_TEXTURE, &active);
    (*gles_angle_fn_glGetBooleanv)(GL_DEPTH_WRITEMASK, &dmask);
    (*gles_angle_fn_glGetIntegerv)(GL_STENCIL_WRITEMASK, &smask);
    (*gles_angle_fn_glGetFloatv)(GL_CURRENT_COLOR, cur_col);
    for (unsigned i = 0; i < 6; i++) {
        en_clip[i] = (*gles_angle_fn_glIsEnabled)(GL_CLIP_PLANE0 + i);
        if (en_clip[i]) {
            (*gles_angle_fn_glDisable)(GL_CLIP_PLANE0 + i);
        }
    }
    for (unsigned u = 0; u < GLES_ANGLE_ES1_TEX_UNITS; u++) {
        (*gles_angle_fn_glActiveTexture)(GL_TEXTURE0 + u);
        en_tex[u] = (*gles_angle_fn_glIsEnabled)(GL_TEXTURE_2D);
        if (u == 0) {
            (*gles_angle_fn_glGetIntegerv)(GL_TEXTURE_BINDING_2D, &tex0);
            (*gles_angle_fn_glGetTexEnviv)(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, &env_mode);
            (*gles_angle_fn_glGetFloatv)(GL_TEXTURE_MATRIX, tex_mat);
        } else if (en_tex[u]) {
            (*gles_angle_fn_glDisable)(GL_TEXTURE_2D);
        }
    }

    if (en_light) (*gles_angle_fn_glDisable)(GL_LIGHTING);
    if (en_fog) (*gles_angle_fn_glDisable)(GL_FOG);
    if (en_blend) (*gles_angle_fn_glDisable)(GL_BLEND);
    if (en_alpha) (*gles_angle_fn_glDisable)(GL_ALPHA_TEST);
    if (en_depth) (*gles_angle_fn_glDisable)(GL_DEPTH_TEST);
    if (en_stencil) (*gles_angle_fn_glDisable)(GL_STENCIL_TEST);
    if (en_cull) (*gles_angle_fn_glDisable)(GL_CULL_FACE);
    if (en_scissor) (*gles_angle_fn_glDisable)(GL_SCISSOR_TEST);
    if (en_poly) (*gles_angle_fn_glDisable)(GL_POLYGON_OFFSET_FILL);
    (*gles_angle_fn_glDepthMask)(GL_FALSE);
    (*gles_angle_fn_glStencilMask)(0);
    (*gles_angle_fn_glColorMask)(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

    (*gles_angle_fn_glActiveTexture)(GL_TEXTURE0);
    (*gles_angle_fn_glEnable)(GL_TEXTURE_2D);
    (*gles_angle_fn_glBindTexture)(GL_TEXTURE_2D, angle_current->logic_tex);
    (*gles_angle_fn_glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    (*gles_angle_fn_glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    (*gles_angle_fn_glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    (*gles_angle_fn_glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    (*gles_angle_fn_glTexSubImage2D)(GL_TEXTURE_2D, 0, rx, ry, rw, rh,
                                     GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    GLint rep = GL_REPLACE;
    (*gles_angle_fn_glTexEnviv)(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, &rep);

    (*gles_angle_fn_glViewport)(0, 0, fb_w, fb_h);
    (*gles_angle_fn_glMatrixMode)(GL_TEXTURE);
    (*gles_angle_fn_glLoadIdentity)();
    (*gles_angle_fn_glMatrixMode)(GL_PROJECTION);
    (*gles_angle_fn_glPushMatrix)();
    (*gles_angle_fn_glLoadIdentity)();
    (*gles_angle_fn_glOrthof)(0.0f, (GLfloat)fb_w, 0.0f, (GLfloat)fb_h, -1.0f, 1.0f);
    (*gles_angle_fn_glMatrixMode)(GL_MODELVIEW);
    (*gles_angle_fn_glPushMatrix)();
    (*gles_angle_fn_glLoadIdentity)();

    float x0 = (float)rx, y0 = (float)ry, x1 = (float)(rx + rw), y1 = (float)(ry + rh);
    float u0 = x0 / (float)fb_w, v0 = y0 / (float)fb_h;
    float u1 = x1 / (float)fb_w, v1 = y1 / (float)fb_h;
    const float qpos[12] = {x0, y0, x1, y0, x1, y1, x0, y0, x1, y1, x0, y1};
    const float qtc[12] = {u0, v0, u1, v0, u1, v1, u0, v0, u1, v1, u0, v1};

    if (angle_current->es1_color.enabled) (*gles_angle_fn_glDisableClientState)(GL_COLOR_ARRAY);
    if (angle_current->es1_normal.enabled) (*gles_angle_fn_glDisableClientState)(GL_NORMAL_ARRAY);
    (*gles_angle_fn_glColor4f)(1, 1, 1, 1);
    (*gles_angle_fn_glEnableClientState)(GL_VERTEX_ARRAY);
    (*gles_angle_fn_glVertexPointer)(2, GL_FLOAT, 0, qpos);
    (*gles_angle_fn_glClientActiveTexture)(GL_TEXTURE0);
    (*gles_angle_fn_glEnableClientState)(GL_TEXTURE_COORD_ARRAY);
    (*gles_angle_fn_glTexCoordPointer)(2, GL_FLOAT, 0, qtc);
    (*gles_angle_fn_glDrawArrays)(GL_TRIANGLES, 0, 6);

    /* Restore client arrays */
    const GLESAngleArray *va = &angle_current->es1_vertex;
    if (va->enabled) {
        (*gles_angle_fn_glVertexPointer)(va->size, va->type, va->stride, va->ptr);
    } else {
        (*gles_angle_fn_glDisableClientState)(GL_VERTEX_ARRAY);
    }
    const GLESAngleArray *t0 = &angle_current->es1_tex[0];
    if (t0->enabled) {
        (*gles_angle_fn_glTexCoordPointer)(t0->size, t0->type, t0->stride, t0->ptr);
    } else {
        (*gles_angle_fn_glDisableClientState)(GL_TEXTURE_COORD_ARRAY);
    }
    (*gles_angle_fn_glClientActiveTexture)(GL_TEXTURE0 + angle_current->es1_client_unit);
    if (angle_current->es1_color.enabled) (*gles_angle_fn_glEnableClientState)(GL_COLOR_ARRAY);
    if (angle_current->es1_normal.enabled) (*gles_angle_fn_glEnableClientState)(GL_NORMAL_ARRAY);

    (*gles_angle_fn_glMatrixMode)(GL_MODELVIEW);
    (*gles_angle_fn_glPopMatrix)();
    (*gles_angle_fn_glMatrixMode)(GL_PROJECTION);
    (*gles_angle_fn_glPopMatrix)();
    (*gles_angle_fn_glMatrixMode)(GL_TEXTURE);
    (*gles_angle_fn_glLoadMatrixf)(tex_mat);
    (*gles_angle_fn_glMatrixMode)(mm);
    (*gles_angle_fn_glViewport)(vp[0], vp[1], vp[2], vp[3]);

    (*gles_angle_fn_glActiveTexture)(GL_TEXTURE0);
    (*gles_angle_fn_glTexEnviv)(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, &env_mode);
    (*gles_angle_fn_glBindTexture)(GL_TEXTURE_2D, (GLuint)tex0);
    if (!en_tex[0]) (*gles_angle_fn_glDisable)(GL_TEXTURE_2D);
    for (unsigned u = 1; u < GLES_ANGLE_ES1_TEX_UNITS; u++) {
        if (en_tex[u]) {
            (*gles_angle_fn_glActiveTexture)(GL_TEXTURE0 + u);
            (*gles_angle_fn_glEnable)(GL_TEXTURE_2D);
        }
    }
    (*gles_angle_fn_glActiveTexture)((GLenum)active);
    for (unsigned i = 0; i < 6; i++) {
        if (en_clip[i]) (*gles_angle_fn_glEnable)(GL_CLIP_PLANE0 + i);
    }
    (*gles_angle_fn_glColor4f)(cur_col[0], cur_col[1], cur_col[2], cur_col[3]);
    (*gles_angle_fn_glDepthMask)(dmask);
    (*gles_angle_fn_glStencilMask)((GLuint)smask);
    if (en_light) (*gles_angle_fn_glEnable)(GL_LIGHTING);
    if (en_fog) (*gles_angle_fn_glEnable)(GL_FOG);
    if (en_blend) (*gles_angle_fn_glEnable)(GL_BLEND);
    if (en_alpha) (*gles_angle_fn_glEnable)(GL_ALPHA_TEST);
    if (en_depth) (*gles_angle_fn_glEnable)(GL_DEPTH_TEST);
    if (en_stencil) (*gles_angle_fn_glEnable)(GL_STENCIL_TEST);
    if (en_cull) (*gles_angle_fn_glEnable)(GL_CULL_FACE);
    if (en_scissor) (*gles_angle_fn_glEnable)(GL_SCISSOR_TEST);
    if (en_poly) (*gles_angle_fn_glEnable)(GL_POLYGON_OFFSET_FILL);
}

/* Software/framebuffer-readback fallback for ES 1.1 GL_COLOR_LOGIC_OP on ANGLE
 * backends without ANGLE_logic_op or EXT_shader_framebuffer_fetch (Metal, D3D11). */
static void gles_angle_draw_logic_op(bool elements, GLenum mode, GLint first,
                                     GLsizei count, GLenum itype,
                                     const void *indices)
{
    GLenum op = angle_current->logic_op;

    if (op == GL_COPY) {
        GLboolean blend = (*gles_angle_fn_glIsEnabled)(GL_BLEND);
        if (blend) (*gles_angle_fn_glDisable)(GL_BLEND);
        gles_angle_draw_inner(elements, mode, first, count, itype, indices);
        if (blend) (*gles_angle_fn_glEnable)(GL_BLEND);
        return;
    }
    if (op == GL_NOOP) {
        GLboolean cmask[4];
        (*gles_angle_fn_glGetBooleanv)(GL_COLOR_WRITEMASK, cmask);
        (*gles_angle_fn_glColorMask)(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        gles_angle_draw_inner(elements, mode, first, count, itype, indices);
        (*gles_angle_fn_glColorMask)(cmask[0], cmask[1], cmask[2], cmask[3]);
        return;
    }
    if (op == GL_CLEAR) {
        GLboolean blend = (*gles_angle_fn_glIsEnabled)(GL_BLEND);
        GLint src_f = GL_ONE, dst_f = GL_ZERO;
        (*gles_angle_fn_glGetIntegerv)(GL_BLEND_SRC, &src_f);
        (*gles_angle_fn_glGetIntegerv)(GL_BLEND_DST, &dst_f);
        (*gles_angle_fn_glEnable)(GL_BLEND);
        (*gles_angle_fn_glBlendFunc)(GL_ZERO, GL_ZERO);
        gles_angle_draw_inner(elements, mode, first, count, itype, indices);
        (*gles_angle_fn_glBlendFunc)((GLenum)src_f, (GLenum)dst_f);
        if (!blend) (*gles_angle_fn_glDisable)(GL_BLEND);
        return;
    }

    GLint draw_fb = 0, kind = GL_NONE, obj = 0, level = 0, face = 0;
    GLint fb_w = 0, fb_h = 0, fb_ifmt = GL_RGBA;
    (*gles_angle_fn_glGetIntegerv)(GL_FRAMEBUFFER_BINDING_OES, &draw_fb);
    if (draw_fb != 0) {
        (*gles_angle_fn_glGetFramebufferAttachmentParameterivOES)(
            GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES,
            GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE_OES, &kind);
        (*gles_angle_fn_glGetFramebufferAttachmentParameterivOES)(
            GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES,
            GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME_OES, &obj);
        if (kind == GL_TEXTURE) {
            (*gles_angle_fn_glGetFramebufferAttachmentParameterivOES)(
                GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES,
                GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL_OES, &level);
            (*gles_angle_fn_glGetFramebufferAttachmentParameterivOES)(
                GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES,
                GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_CUBE_MAP_FACE_OES, &face);
            GLESAngleTexMeta *m = g_hash_table_lookup(
                angle_current->tex_meta, gles_level_key((uint32_t)obj, (unsigned)level));
            if (m) {
                fb_w = m->w;
                fb_h = m->h;
                fb_ifmt = m->ifmt;
            }
        } else if (kind == GL_RENDERBUFFER_OES) {
            GLint saved_rb = 0;
            (*gles_angle_fn_glGetIntegerv)(GL_RENDERBUFFER_BINDING_OES, &saved_rb);
            (*gles_angle_fn_glBindRenderbufferOES)(GL_RENDERBUFFER_OES, (GLuint)obj);
            (*gles_angle_fn_glGetRenderbufferParameterivOES)(
                GL_RENDERBUFFER_OES, GL_RENDERBUFFER_WIDTH_OES, &fb_w);
            (*gles_angle_fn_glGetRenderbufferParameterivOES)(
                GL_RENDERBUFFER_OES, GL_RENDERBUFFER_HEIGHT_OES, &fb_h);
            (*gles_angle_fn_glBindRenderbufferOES)(GL_RENDERBUFFER_OES, (GLuint)saved_rb);
        }
    } else if (angle_display != EGL_NO_DISPLAY && angle_current->surface != EGL_NO_SURFACE) {
        EGLint ew = 0, eh = 0;
        eglQuerySurface(angle_display, angle_current->surface, EGL_WIDTH, &ew);
        eglQuerySurface(angle_display, angle_current->surface, EGL_HEIGHT, &eh);
        fb_w = (GLint)ew;
        fb_h = (GLint)eh;
    }
    if (fb_w <= 0 || fb_h <= 0) {
        gles_angle_draw_inner(elements, mode, first, count, itype, indices);
        return;
    }

    GLint vp[4] = {0}, sc[4] = {0};
    (*gles_angle_fn_glGetIntegerv)(GL_VIEWPORT, vp);
    GLboolean sc_on = (*gles_angle_fn_glIsEnabled)(GL_SCISSOR_TEST);
    if (sc_on) {
        (*gles_angle_fn_glGetIntegerv)(GL_SCISSOR_BOX, sc);
    }
    GLint rx0 = MAX(0, vp[0]);
    GLint ry0 = MAX(0, vp[1]);
    GLint rx1 = MIN(fb_w, vp[0] + vp[2]);
    GLint ry1 = MIN(fb_h, vp[1] + vp[3]);
    if (sc_on) {
        rx0 = MAX(rx0, sc[0]);
        ry0 = MAX(ry0, sc[1]);
        rx1 = MIN(rx1, sc[0] + sc[2]);
        ry1 = MIN(ry1, sc[1] + sc[3]);
    }
    GLint rw = rx1 - rx0, rh = ry1 - ry0;
    if (rw <= 0 || rh <= 0) {
        return;
    }

    size_t npix = (size_t)rw * (size_t)rh;
    size_t nbytes = npix * 4;
    g_autofree uint8_t *dst = g_try_malloc(nbytes);
    g_autofree uint8_t *pass1 = g_try_malloc(nbytes);
    g_autofree uint8_t *pass2 = g_try_malloc(nbytes);
    if (!dst || !pass1 || !pass2) {
        gles_angle_draw_inner(elements, mode, first, count, itype, indices);
        return;
    }

    GLint pack_align = 4, unpack_align = 4, saved_row_len = angle_current->row_length;
    GLboolean cmask[4], dmask = GL_TRUE, blend = (*gles_angle_fn_glIsEnabled)(GL_BLEND);
    GLint smask = 0xff, active = GL_TEXTURE0, tex0 = 0;
    GLfloat clear_col[4] = {0, 0, 0, 0};
    (*gles_angle_fn_glGetIntegerv)(GL_PACK_ALIGNMENT, &pack_align);
    (*gles_angle_fn_glGetIntegerv)(GL_UNPACK_ALIGNMENT, &unpack_align);
    (*gles_angle_fn_glGetBooleanv)(GL_COLOR_WRITEMASK, cmask);
    (*gles_angle_fn_glGetBooleanv)(GL_DEPTH_WRITEMASK, &dmask);
    (*gles_angle_fn_glGetIntegerv)(GL_STENCIL_WRITEMASK, &smask);
    (*gles_angle_fn_glGetFloatv)(GL_COLOR_CLEAR_VALUE, clear_col);
    (*gles_angle_fn_glGetIntegerv)(GL_ACTIVE_TEXTURE, &active);
    (*gles_angle_fn_glActiveTexture)(GL_TEXTURE0);
    (*gles_angle_fn_glGetIntegerv)(GL_TEXTURE_BINDING_2D, &tex0);

    (*gles_angle_fn_glPixelStorei)(GL_PACK_ALIGNMENT, 1);
    (*gles_angle_fn_glPixelStorei)(GL_UNPACK_ALIGNMENT, 1);
    angle_current->row_length = 0;
    (*gles_angle_fn_glReadPixels)(rx0, ry0, rw, rh, GL_RGBA, GL_UNSIGNED_BYTE, dst);

    if (!angle_current->logic_tex) {
        (*gles_angle_fn_glGenTextures)(1, &angle_current->logic_tex);
        angle_current->logic_tex_w = 0;
        angle_current->logic_tex_h = 0;
    }
    if (angle_current->logic_tex_w != fb_w || angle_current->logic_tex_h != fb_h) {
        (*gles_angle_fn_glBindTexture)(GL_TEXTURE_2D, angle_current->logic_tex);
        (*gles_angle_fn_glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        (*gles_angle_fn_glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        (*gles_angle_fn_glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        (*gles_angle_fn_glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        (*gles_angle_fn_glTexImage2D)(GL_TEXTURE_2D, 0, GL_RGBA, fb_w, fb_h, 0,
                                      GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        angle_current->logic_tex_w = fb_w;
        angle_current->logic_tex_h = fb_h;
        (*gles_angle_fn_glBindTexture)(GL_TEXTURE_2D, (GLuint)tex0);
    }
    (*gles_angle_fn_glActiveTexture)((GLenum)active);

    bool swapped_att = false;
    if (draw_fb != 0) {
        (*gles_angle_fn_glFramebufferTexture2DOES)(
            GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES,
            GL_TEXTURE_2D, angle_current->logic_tex, 0);
        swapped_att = (*gles_angle_fn_glCheckFramebufferStatusOES)(GL_FRAMEBUFFER_OES) ==
                      GL_FRAMEBUFFER_COMPLETE_OES;
        if (!swapped_att) {
            if (kind == GL_TEXTURE) {
                (*gles_angle_fn_glFramebufferTexture2DOES)(
                    GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES,
                    face ? (GLenum)face : GL_TEXTURE_2D, (GLuint)obj, level);
            } else if (kind == GL_RENDERBUFFER_OES) {
                (*gles_angle_fn_glFramebufferRenderbufferOES)(
                    GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES,
                    GL_RENDERBUFFER_OES, (GLuint)obj);
            }
        }
    }

    if (blend) (*gles_angle_fn_glDisable)(GL_BLEND);
    (*gles_angle_fn_glColorMask)(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

    /* Pass 1: clear scratch to 0x00000000, test depth/stencil without writing them. */
    (*gles_angle_fn_glDepthMask)(GL_FALSE);
    (*gles_angle_fn_glStencilMask)(0);
    (*gles_angle_fn_glEnable)(GL_SCISSOR_TEST);
    (*gles_angle_fn_glScissor)(rx0, ry0, rw, rh);
    (*gles_angle_fn_glClearColor)(0.0f, 0.0f, 0.0f, 0.0f);
    (*gles_angle_fn_glClear)(GL_COLOR_BUFFER_BIT);
    if (sc_on) {
        (*gles_angle_fn_glScissor)(sc[0], sc[1], sc[2], sc[3]);
    } else {
        (*gles_angle_fn_glDisable)(GL_SCISSOR_TEST);
    }
    gles_angle_draw_inner(elements, mode, first, count, itype, indices);
    (*gles_angle_fn_glReadPixels)(rx0, ry0, rw, rh, GL_RGBA, GL_UNSIGNED_BYTE, pass1);

    /* Pass 2: clear scratch to 0xffffffff, restore depth/stencil write masks so
     * they update once on the actual draw. */
    (*gles_angle_fn_glDepthMask)(dmask);
    (*gles_angle_fn_glStencilMask)((GLuint)smask);
    (*gles_angle_fn_glEnable)(GL_SCISSOR_TEST);
    (*gles_angle_fn_glScissor)(rx0, ry0, rw, rh);
    (*gles_angle_fn_glClearColor)(1.0f, 1.0f, 1.0f, 1.0f);
    (*gles_angle_fn_glClear)(GL_COLOR_BUFFER_BIT);
    if (sc_on) {
        (*gles_angle_fn_glScissor)(sc[0], sc[1], sc[2], sc[3]);
    } else {
        (*gles_angle_fn_glDisable)(GL_SCISSOR_TEST);
    }
    gles_angle_draw_inner(elements, mode, first, count, itype, indices);
    (*gles_angle_fn_glReadPixels)(rx0, ry0, rw, rh, GL_RGBA, GL_UNSIGNED_BYTE, pass2);

    gles_angle_logic_op_apply(op, dst, pass1, pass2, npix, cmask);

    if (swapped_att) {
        if (kind == GL_TEXTURE) {
            (*gles_angle_fn_glFramebufferTexture2DOES)(
                GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES,
                face ? (GLenum)face : GL_TEXTURE_2D, (GLuint)obj, level);
        } else if (kind == GL_RENDERBUFFER_OES) {
            (*gles_angle_fn_glFramebufferRenderbufferOES)(
                GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES,
                GL_RENDERBUFFER_OES, (GLuint)obj);
        }
    }

    if (draw_fb != 0 && kind == GL_TEXTURE && face == 0 &&
        (fb_ifmt == GL_RGBA || fb_ifmt == GL_BGRA_EXT)) {
        GLenum upload_fmt = GL_RGBA;
        if (fb_ifmt == GL_BGRA_EXT) {
            for (size_t i = 0; i < npix; i++) {
                uint8_t r = dst[i * 4 + 0];
                dst[i * 4 + 0] = dst[i * 4 + 2];
                dst[i * 4 + 2] = r;
            }
            upload_fmt = GL_BGRA_EXT;
        }
        (*gles_angle_fn_glActiveTexture)(GL_TEXTURE0);
        (*gles_angle_fn_glBindTexture)(GL_TEXTURE_2D, (GLuint)obj);
        (*gles_angle_fn_glTexSubImage2D)(GL_TEXTURE_2D, level, rx0, ry0, rw, rh,
                                         upload_fmt, GL_UNSIGNED_BYTE, dst);
        (*gles_angle_fn_glBindTexture)(GL_TEXTURE_2D, (GLuint)tex0);
        (*gles_angle_fn_glActiveTexture)((GLenum)active);
    } else {
        gles_angle_es1_blit_rgba(fb_w, fb_h, rx0, ry0, rw, rh, dst);
    }

    (*gles_angle_fn_glClearColor)(clear_col[0], clear_col[1], clear_col[2], clear_col[3]);
    (*gles_angle_fn_glColorMask)(cmask[0], cmask[1], cmask[2], cmask[3]);
    if (blend) (*gles_angle_fn_glEnable)(GL_BLEND);
    (*gles_angle_fn_glPixelStorei)(GL_PACK_ALIGNMENT, pack_align);
    (*gles_angle_fn_glPixelStorei)(GL_UNPACK_ALIGNMENT, unpack_align);
    angle_current->row_length = saved_row_len;
}

#endif /* GLES_ANGLE_FUNCTIONS */
#endif /* HW_ARM_GLES_ANGLE_DRAW_H */
