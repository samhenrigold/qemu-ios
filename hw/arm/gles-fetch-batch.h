/* Conservative framebuffer-fetch scheduling. Capture the vertex shader's
 * actual clip positions, then preserve input order for every pair whose
 * expanded screen-space bounds intersect. Only independent primitives may
 * share a native draw/barrier (desktop GL) or framebuffer copy (ANGLE ES3).
 * No guest shader assumptions or assets. */
#define GLES_FETCH_GRID 32
static uint64_t gles_fetch_batch_triangles, gles_fetch_batch_draws;

typedef struct {
    int x0, y0, x1, y1;
    bool valid, full;
} GLESFetchBatchRect;

static inline uint32_t gles_fetch_tri_raw_vertex(uint32_t mode, uint32_t tri,
                                                 unsigned v)
{
    if (mode == GL_TRIANGLE_FAN) {
        return v == 0 ? 0 : tri + v;
    }
    if (mode == GL_TRIANGLE_STRIP) {
        if (tri & 1) {
            return tri + (v == 0 ? 1u : v == 1 ? 0u : 2u);
        }
        return tri + v;
    }
    return tri * 3 + v;
}

/* Partition `triangles` into spatially independent batches using a 32x32 grid
 * expanded by 2 pixels. `positions` holds clip-space vec4s indexed by either
 * `t * 3 + v` (when `per_vertex` is false, desktop TF of triangles) or vertex
 * index `idx` (when `per_vertex` is true, ANGLE ES3 GL_POINTS TF).
 * Returns the number of batches (<= triangles). */
static unsigned gles_fetch_schedule(uint32_t mode, unsigned triangles,
                                    const uint8_t *indices,
                                    unsigned index_bytes,
                                    const GLfloat *positions, bool per_vertex,
                                    const GLint viewport[4],
                                    unsigned *levels, unsigned *offsets,
                                    GLuint *ordered,
                                    GLESFetchBatchRect *rects)
{
    unsigned grid[GLES_FETCH_GRID][GLES_FETCH_GRID] = {{0}};
    unsigned batches = 0;

    memset(offsets, 0, ((size_t)triangles + 1) * sizeof(*offsets));
    if (rects) {
        memset(rects, 0, (size_t)triangles * sizeof(*rects));
    }
    for (unsigned t = 0; t < triangles; t++) {
        double lo[2] = {INFINITY, INFINITY}, hi[2] = {-INFINITY, -INFINITY};
        bool finite = true;
        for (unsigned vertex = 0; vertex < 3; vertex++) {
            uint32_t raw = gles_fetch_tri_raw_vertex(mode, t, vertex);
            uint32_t idx = indices ? gles_index(indices, index_bytes, raw) : raw;
            const GLfloat *p = positions + (size_t)(per_vertex ? idx : t * 3 + vertex) * 4;
            if (!isfinite(p[0]) || !isfinite(p[1]) || !isfinite(p[2]) ||
                !isfinite(p[3]) || p[3] <= 0) {
                finite = false;
                break;
            }
            for (unsigned axis = 0; axis < 2; axis++) {
                double value = (double)p[axis] / p[3];
                lo[axis] = MIN(lo[axis], value);
                hi[axis] = MAX(hi[axis], value);
            }
        }
        unsigned low[2] = {0, 0},
                 high[2] = {GLES_FETCH_GRID - 1, GLES_FETCH_GRID - 1};
        if (finite) {
            for (unsigned axis = 0; axis < 2; axis++) {
                /* Expand by two pixels before quantizing: shared edges and
                 * rasterizer rounding must never become false independence. */
                double margin = 2.0 * GLES_FETCH_GRID / viewport[axis + 2];
                double a = (lo[axis] + 1) * (GLES_FETCH_GRID / 2.0) - margin;
                double b = (hi[axis] + 1) * (GLES_FETCH_GRID / 2.0) + margin;
                low[axis] =
                    (unsigned)MAX(0, MIN(GLES_FETCH_GRID - 1, floor(a)));
                high[axis] =
                    (unsigned)MAX(0, MIN(GLES_FETCH_GRID - 1, floor(b)));
            }
        }
        unsigned level = 0;
        for (unsigned y = low[1]; y <= high[1]; y++) {
            for (unsigned x = low[0]; x <= high[0]; x++) {
                level = MAX(level, grid[y][x]);
            }
        }
        for (unsigned y = low[1]; y <= high[1]; y++) {
            for (unsigned x = low[0]; x <= high[0]; x++) {
                grid[y][x] = level + 1;
            }
        }
        levels[t] = level;
        offsets[level + 1] += 3;
        batches = MAX(batches, level + 1);
        if (rects) {
            GLESFetchBatchRect *r = &rects[level];
            if (!finite) {
                r->full = true;
            } else if (!r->full) {
                int px0 = (int)floor(viewport[0] + (lo[0] + 1.0) * 0.5 * viewport[2]) - 2;
                int py0 = (int)floor(viewport[1] + (lo[1] + 1.0) * 0.5 * viewport[3]) - 2;
                int px1 = (int)ceil(viewport[0] + (hi[0] + 1.0) * 0.5 * viewport[2]) + 2;
                int py1 = (int)ceil(viewport[1] + (hi[1] + 1.0) * 0.5 * viewport[3]) + 2;
                if (!r->valid) {
                    r->x0 = px0; r->y0 = py0; r->x1 = px1; r->y1 = py1;
                    r->valid = true;
                } else {
                    r->x0 = MIN(r->x0, px0);
                    r->y0 = MIN(r->y0, py0);
                    r->x1 = MAX(r->x1, px1);
                    r->y1 = MAX(r->y1, py1);
                }
            }
        }
    }
    for (unsigned b = 1; b <= batches; b++) {
        offsets[b] += offsets[b - 1];
    }
    /* Stable grouping: overlapping bounds strictly increase the level; any
     * reorder within a level is between primitives with disjoint pixels. */
    for (unsigned t = 0; t < triangles; t++) {
        unsigned out = offsets[levels[t]];
        offsets[levels[t]] += 3;
        for (unsigned v = 0; v < 3; v++) {
            uint32_t raw = gles_fetch_tri_raw_vertex(mode, t, v);
            ordered[out + v] = indices ? gles_index(indices, index_bytes, raw) : raw;
        }
    }
    return batches;
}

static bool gles_fetch_capture_supported(void)
{
#ifdef GLES_HOST_ANGLE
    return gles_angle_es3();
#else
    const char *extensions = (const char *)glGetString(GL_EXTENSIONS);
    return extensions && strstr(extensions, "GL_EXT_transform_feedback ");
#endif
}

/* Called with a complete host copy of the guest arrays and indices. The
 * capture is before clipping/culling and writes no framebuffer samples. */
static bool gles_fetch_batch_draw(GLESFetchProgram *fetch_program,
                                  uint32_t mode, uint32_t count,
                                  const uint8_t *indices, unsigned index_bytes)
{
#ifdef GLES_HOST_ANGLE
    if ((mode != GL_TRIANGLES && mode != GL_TRIANGLE_STRIP && mode != GL_TRIANGLE_FAN) ||
        count > 262144 || !gles_fetch_capture_supported()) {
        return false;
    }
    unsigned triangles = mode == GL_TRIANGLES ? count / 3 : count >= 3 ? count - 2 : 0;
    if (triangles < 2) {
        return false;
    }
    GLint program = 0, varyings = 0, viewport[4] = {0};
    glGetIntegerv(GL_CURRENT_PROGRAM, &program);
    glGetProgramiv(program, GL_TRANSFORM_FEEDBACK_VARYINGS, &varyings);
    glGetIntegerv(GL_VIEWPORT, viewport);
    if (varyings != 1 || viewport[2] <= 0 || viewport[3] <= 0 ||
        glIsEnabled(GL_RASTERIZER_DISCARD)) {
        return false;
    }
    unsigned capture_verts = count;
    if (indices) {
        uint32_t max_i = 0;
        for (uint32_t i = 0; i < count; i++) {
            uint32_t idx = gles_index(indices, index_bytes, i);
            if (idx > max_i) {
                max_i = idx;
            }
        }
        capture_verts = max_i + 1;
        if (capture_verts > 262144) {
            return false;
        }
    }
    size_t bytes = (size_t)capture_verts * 4 * sizeof(GLfloat);
    size_t out_indices = (size_t)triangles * 3;
    g_autofree GLfloat *positions = g_try_malloc(bytes);
    g_autofree GLuint *ordered = g_try_malloc(out_indices * sizeof(GLuint));
    g_autofree unsigned *levels = g_try_malloc((size_t)triangles * sizeof(unsigned));
    g_autofree unsigned *offsets = g_try_malloc(((size_t)triangles + 1) * sizeof(unsigned));
    g_autofree GLESFetchBatchRect *rects =
        g_try_malloc((size_t)triangles * sizeof(GLESFetchBatchRect));
    if (!positions || !ordered || !levels || !offsets || !rects) {
        return false;
    }
    GLint general = 0, indexed = 0;
    GLint64 start = 0, length = 0;
    glGetIntegerv(GL_TRANSFORM_FEEDBACK_BUFFER_BINDING, &general);
    glGetIntegeri_v(GL_TRANSFORM_FEEDBACK_BUFFER_BINDING, 0, &indexed);
    if (indexed) {
        glGetInteger64i_v(GL_TRANSFORM_FEEDBACK_BUFFER_START, 0, &start);
        glGetInteger64i_v(GL_TRANSFORM_FEEDBACK_BUFFER_SIZE, 0, &length);
    }
    if (bytes > gh.fetch_position_bytes) {
        if (!gles_budget_ok(gh.fetch_position_bytes, bytes)) {
            return false;
        }
        uint64_t previous;
        if (!gles_charge(gles_charge_table(true),
                         gles_charge_key(GLES_CHARGE_CAPTURE, 0, 0, 0), bytes,
                         &previous)) {
            return false;
        }
        if (!gh.fetch_position_buffer) {
            gh.fetch_position_buffer = gles_private_name(glIsBuffer);
        }
        glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, gh.fetch_position_buffer);
        glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, (GLsizeiptr)bytes, NULL,
                     GL_STREAM_READ);
        if (glGetError() != GL_NO_ERROR) {
            gles_charge(gles_charge_table(true),
                        gles_charge_key(GLES_CHARGE_CAPTURE, 0, 0, 0), previous,
                        NULL);
            glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, (GLuint)general);
            return false;
        }
        gh.fetch_position_bytes = bytes;
    }
    glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, gh.fetch_position_buffer);
    glEnable(GL_RASTERIZER_DISCARD);
    glBeginTransformFeedback(GL_POINTS);
    (*gles_angle_fn_glDrawArrays)(GL_POINTS, 0, (GLsizei)capture_verts);
    glEndTransformFeedback();
    glDisable(GL_RASTERIZER_DISCARD);
    void *mapped = glMapBufferRange(GL_TRANSFORM_FEEDBACK_BUFFER, 0,
                                    (GLsizeiptr)bytes, GL_MAP_READ_BIT);
    bool map_ok = mapped != NULL;
    if (mapped) {
        memcpy(positions, mapped, bytes);
        glUnmapBuffer(GL_TRANSFORM_FEEDBACK_BUFFER);
    }
    GLenum error = glGetError();
    if (indexed && length > 0) {
        glBindBufferRange(GL_TRANSFORM_FEEDBACK_BUFFER, 0, (GLuint)indexed,
                          (GLintptr)start, (GLsizeiptr)length);
    } else {
        glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, (GLuint)indexed);
    }
    glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, (GLuint)general);
    if (!map_ok || error) {
        return false;
    }

    unsigned batches = gles_fetch_schedule(mode, triangles, indices, index_bytes,
                                           positions, true, viewport,
                                           levels, offsets, ordered, rects);
    unsigned first = 0;
    for (unsigned b = 0; b < batches; b++) {
        bool copied;
        if (b == 0 || rects[b - 1].full) {
            copied = gles_fetch_copy_rect(fetch_program, 0, 0, 0, 0, true);
        } else if (rects[b - 1].valid) {
            GLESFetchBatchRect *r = &rects[b - 1];
            copied = gles_fetch_copy_rect(fetch_program, r->x0, r->y0,
                                          r->x1 - r->x0, r->y1 - r->y0, false);
        } else {
            copied = true;
        }
        if (!copied) {
            return false;
        }
        (*gles_angle_fn_glDrawElements)(GL_TRIANGLES, (GLsizei)(offsets[b] - first),
                                        GL_UNSIGNED_INT, ordered + first);
        first = offsets[b];
    }
    gles_fetch_batch_triangles += triangles;
    gles_fetch_batch_draws += batches;
    return true;
#else
    (void)fetch_program;
    if (mode != GL_TRIANGLES || count < 72 || count > 262144 ||
        !gles_fetch_capture_supported()) {
        return false;
    }
    GLint program = 0, varyings = 0, viewport[4] = {0};
    glGetIntegerv(GL_CURRENT_PROGRAM, &program);
    glGetProgramiv(program, GL_TRANSFORM_FEEDBACK_VARYINGS_EXT, &varyings);
    glGetIntegerv(GL_VIEWPORT, viewport);
    if (varyings != 1 || viewport[2] <= 0 || viewport[3] <= 0 ||
        glIsEnabled(GL_RASTERIZER_DISCARD_EXT)) {
        return false;
    }
    unsigned triangles = count / 3;
    count = triangles * 3;
    size_t bytes = (size_t)count * 4 * sizeof(GLfloat);
    g_autofree GLfloat *positions = g_try_malloc(bytes);
    g_autofree GLuint *ordered = g_try_malloc((size_t)count * sizeof(GLuint));
    g_autofree unsigned *levels =
        g_try_malloc((size_t)triangles * sizeof(unsigned));
    g_autofree unsigned *offsets =
        g_try_malloc0(((size_t)triangles + 1) * sizeof(unsigned));
    if (!positions || !ordered || !levels || !offsets) {
        return false;
    }
    GLint general = 0, indexed = 0, start = 0, length = 0;
    glGetIntegerv(GL_TRANSFORM_FEEDBACK_BUFFER_BINDING_EXT, &general);
    glGetIntegerIndexedvEXT(GL_TRANSFORM_FEEDBACK_BUFFER_BINDING_EXT, 0,
                            &indexed);
    if (indexed) {
        glGetIntegerIndexedvEXT(GL_TRANSFORM_FEEDBACK_BUFFER_START_EXT, 0,
                                &start);
        glGetIntegerIndexedvEXT(GL_TRANSFORM_FEEDBACK_BUFFER_SIZE_EXT, 0,
                                &length);
    }
    if (bytes > gh.fetch_position_bytes) {
        if (!gles_budget_ok(gh.fetch_position_bytes, bytes)) {
            return false;
        }
        uint64_t previous;
        if (!gles_charge(gles_charge_table(true),
                         gles_charge_key(GLES_CHARGE_CAPTURE, 0, 0, 0), bytes,
                         &previous)) {
            return false;
        }
        if (!gh.fetch_position_buffer) {
            gh.fetch_position_buffer = gles_private_name(glIsBuffer);
        }
        glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER_EXT,
                     gh.fetch_position_buffer);
        glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER_EXT, bytes, NULL,
                     GL_STREAM_READ);
        if (glGetError() != GL_NO_ERROR) {
            gles_charge(gles_charge_table(true),
                        gles_charge_key(GLES_CHARGE_CAPTURE, 0, 0, 0), previous,
                        NULL);
            glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER_EXT, general);
            return false;
        }
        gh.fetch_position_bytes = bytes;
    }
    glBindBufferBaseEXT(GL_TRANSFORM_FEEDBACK_BUFFER_EXT, 0,
                        gh.fetch_position_buffer);
    bool unlocked = gles_native_begin();
    glEnable(GL_RASTERIZER_DISCARD_EXT);
    glBeginTransformFeedbackEXT(GL_TRIANGLES);
    if (indices) {
        glDrawElements(GL_TRIANGLES, count,
                       index_bytes == 1 ? GL_UNSIGNED_BYTE : GL_UNSIGNED_SHORT,
                       indices);
    } else {
        glDrawArrays(GL_TRIANGLES, 0, count);
    }
    glEndTransformFeedbackEXT();
    glDisable(GL_RASTERIZER_DISCARD_EXT);
    glGetBufferSubData(GL_TRANSFORM_FEEDBACK_BUFFER_EXT, 0, bytes, positions);
    GLenum error = glGetError();
    if (indexed && length > 0) {
        glBindBufferRangeEXT(GL_TRANSFORM_FEEDBACK_BUFFER_EXT, 0, indexed,
                             start, length);
    } else {
        glBindBufferBaseEXT(GL_TRANSFORM_FEEDBACK_BUFFER_EXT, 0, indexed);
    }
    glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER_EXT, general);
    if (error) {
        gles_native_end(unlocked);
        return false;
    }

    unsigned batches = gles_fetch_schedule(mode, triangles, indices, index_bytes,
                                           positions, false, viewport,
                                           levels, offsets, ordered, NULL);
    unsigned first = 0;
    for (unsigned b = 0; b < batches; b++) {
        glTextureBarrierNV();
        glDrawElements(GL_TRIANGLES, offsets[b] - first, GL_UNSIGNED_INT,
                       ordered + first);
        first = offsets[b];
    }
    gles_native_end(unlocked);
    gles_fetch_batch_triangles += triangles;
    gles_fetch_batch_draws += batches;
    return true;
#endif
}
