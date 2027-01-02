/* Experimental EGL lifetime adapter for the existing guest executor.
 * Each guest context has its own native state; the group retains a root only
 * for the shared namespace. No window/swap or second transport is involved.
 * A guest ES 2.0 context is an ANGLE ES 2.0 (or later) context, the rest ES 1.1:
 * ANGLE runs no fixed function in a programmable context, nor shaders in an ES1 one. */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <glib/gstdio.h>
#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#endif
#include "gles-host-angle-gl.h"
#ifndef EGL_FEATURE_OVERRIDES_ENABLED_ANGLE
#define EGL_FEATURE_OVERRIDES_ENABLED_ANGLE 0x3466
#endif
#ifndef EGL_PLATFORM_ANGLE_ANGLE
#define EGL_PLATFORM_ANGLE_ANGLE 0x3202
#endif
#ifndef EGL_PLATFORM_ANGLE_TYPE_ANGLE
#define EGL_PLATFORM_ANGLE_TYPE_ANGLE 0x3203
#endif
#ifndef EGL_PLATFORM_ANGLE_TYPE_DEFAULT_ANGLE
#define EGL_PLATFORM_ANGLE_TYPE_DEFAULT_ANGLE 0x3206
#endif
#ifndef EGL_PLATFORM_ANGLE_TYPE_D3D11_ANGLE
#define EGL_PLATFORM_ANGLE_TYPE_D3D11_ANGLE 0x3208
#endif
#ifndef EGL_PLATFORM_ANGLE_TYPE_OPENGL_ANGLE
#define EGL_PLATFORM_ANGLE_TYPE_OPENGL_ANGLE 0x320D
#endif
#ifndef EGL_PLATFORM_ANGLE_TYPE_VULKAN_ANGLE
#define EGL_PLATFORM_ANGLE_TYPE_VULKAN_ANGLE 0x3450
#endif
#ifndef EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE
#define EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE 0x3489
#endif
#ifndef EGL_ANDROID_blob_cache
typedef intptr_t EGLsizeiANDROID;
typedef void (*EGLSetBlobFuncANDROID)(const void *key, EGLsizeiANDROID keySize,
                                      const void *value, EGLsizeiANDROID valueSize);
typedef EGLsizeiANDROID (*EGLGetBlobFuncANDROID)(const void *key, EGLsizeiANDROID keySize,
                                                 void *value, EGLsizeiANDROID valueSize);
typedef void (EGLAPIENTRYP PFNEGLSETBLOBCACHEFUNCSANDROIDPROC)(EGLDisplay dpy,
                                                               EGLSetBlobFuncANDROID set,
                                                               EGLGetBlobFuncANDROID get);
#endif
#define CGLContextObj GLESAngleContextRef
#define CGLSetCurrentContext gles_angle_set_current
#define CGLRetainContext gles_angle_retain
#define CGLReleaseContext gles_angle_release
typedef struct {
    GLsizei w, h;
    GLint ifmt;
} GLESAngleTexMeta;
typedef struct {
    GLint size;
    GLenum type;
    GLsizei stride;
    GLboolean normalized;
    const void *ptr;
    bool enabled;
} GLESAngleArray;
typedef struct GLESAngleContext {
    EGLContext context;
    EGLSurface surface;
    unsigned refs;
    bool es2;
    bool es3;
    uint8_t active_unit;    /* cached GL_ACTIVE_TEXTURE - GL_TEXTURE0 (0..7) */
    uint8_t rect_on_mask;   /* bitmask of rect_on[0..7] for O(1) draw fast path */
    GLint row_length;       /* GL_UNPACK_ROW_LENGTH in an ES1 context, which keeps it here (below) */
    uint8_t *unpack_buf;    /* reusable scratch buffer for strided ES1 texture uploads */
    size_t unpack_cap;
    /* GL_TEXTURE_RECTANGLE, per unit (below), and the group's rectangle textures' level-0 sizes. */
    GLuint rect[8];
    bool rect_on[8];
    GHashTable *rect_size;
    GHashTable *tex_meta;   /* gles_level_key -> GLESAngleTexMeta*, for ES snapshot readback */
    /* Drawing parity state: wide/smooth line expansion and ES1 color logic ops. */
    GLfloat host_max_line_width;
    GLfloat line_width;
    bool line_smooth;
    bool logic_op_on;
    GLenum logic_op;
    int8_t has_native_logic_op;
    uint8_t es1_client_unit;
    GLESAngleArray es1_vertex, es1_color, es1_normal, es1_tex[4];
    GLESAngleArray es2_attr[16];
    GLuint cur_program;
    GHashTable *line_progs;
    GLuint line_tf_buf;
    size_t line_tf_bytes;
    GLuint logic_tex;
    GLint logic_tex_w, logic_tex_h;
} *CGLContextObj;
static void gles_angle_draw_cleanup(CGLContextObj c);
static void gles_angle_line_prog_invalidate(GLuint orig_prog);
static EGLDisplay angle_display = EGL_NO_DISPLAY;
static EGLConfig angle_config;
static __thread CGLContextObj angle_current;

#ifdef _WIN32
typedef HMODULE GLESAngleLib;
static GLESAngleLib gles_angle_lib_open(const char *path) { return LoadLibraryA(path); }
static void *gles_angle_lib_sym(GLESAngleLib lib, const char *name) { return (void *)GetProcAddress(lib, name); }
static void gles_angle_lib_close(GLESAngleLib lib) { FreeLibrary(lib); }
static const char *gles_angle_lib_err(void) { return "LoadLibraryA failed"; }
#else
typedef void *GLESAngleLib;
static GLESAngleLib gles_angle_lib_open(const char *path) { return dlopen(path, RTLD_NOW | RTLD_LOCAL); }
static void *gles_angle_lib_sym(GLESAngleLib lib, const char *name) { return dlsym(lib, name); }
static void gles_angle_lib_close(GLESAngleLib lib) { dlclose(lib); }
static const char *gles_angle_lib_err(void) { const char *e = dlerror(); return e ? e : "dlopen failed"; }
#endif

/* libEGL and libGLESv2 beside the emulator (@rpath on macOS, executable directory on Windows,
 * rpath/$ORIGIN on Linux), else in GLES_ANGLE_DIR if configured; false if unavailable. */
static bool gles_angle_load(void)
{
    static int loaded = -1;
    if (loaded >= 0) return loaded;
    GLESAngleLib egl = NULL, gles = NULL;
#ifdef _WIN32
    char exe_dir[MAX_PATH] = "";
    DWORD n = GetModuleFileNameA(NULL, exe_dir, sizeof(exe_dir));
    if (n > 0 && n < sizeof(exe_dir)) {
        char *slash = strrchr(exe_dir, '\\');
        if (!slash) slash = strrchr(exe_dir, '/');
        if (slash) *slash = '\0';
        else exe_dir[0] = '\0';
    }
    const char *dirs[] = {
        exe_dir[0] ? exe_dir : NULL,
#ifdef GLES_ANGLE_DIR
        GLES_ANGLE_DIR,
#endif
        "",
    };
    const char *egl_name = "libEGL.dll", *gles_name = "libGLESv2.dll";
#elif defined(__APPLE__)
    const char *dirs[] = {
        "@rpath",
#ifdef GLES_ANGLE_DIR
        GLES_ANGLE_DIR,
#endif
    };
    const char *egl_name = "libEGL.dylib", *gles_name = "libGLESv2.dylib";
#else
    const char *dirs[] = {
#ifdef GLES_ANGLE_DIR
        GLES_ANGLE_DIR,
#endif
        "",
    };
    const char *egl_name = "libEGL.so", *gles_name = "libGLESv2.so";
#endif
    for (unsigned i = 0; i < G_N_ELEMENTS(dirs) && !(egl && gles); i++) {
        if (!dirs[i]) continue;
        g_autofree char *e = dirs[i][0] ? g_strdup_printf("%s/%s", dirs[i], egl_name) : g_strdup(egl_name);
        g_autofree char *g = dirs[i][0] ? g_strdup_printf("%s/%s", dirs[i], gles_name) : g_strdup(gles_name);
        if (egl) gles_angle_lib_close(egl);
        if (gles) gles_angle_lib_close(gles);
        egl = gles_angle_lib_open(e);
        gles = egl ? gles_angle_lib_open(g) : NULL;
    }
    loaded = egl && gles;
#define GLES_ANGLE_LOAD(name) \
    if (loaded && !(gles_angle_fn_##name = gles_angle_lib_sym(#name[0] == 'e' ? egl : gles, #name))) { \
        fprintf(stderr, "[gles-angle] no %s in ANGLE\n", #name); \
        loaded = 0; \
    }
    GLES_ANGLE_FUNCTIONS(GLES_ANGLE_LOAD)
#undef GLES_ANGLE_LOAD
    if (!loaded) fprintf(stderr, "[gles-angle] ANGLE is not available: %s\n", egl && gles ? "entry points" : gles_angle_lib_err());
    return loaded;
}

static EGLDisplay gles_angle_open_display(PFNEGLGETPLATFORMDISPLAYPROC get)
{
    static const EGLint backends[] = {
#if defined(__APPLE__)
        EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE,
#elif defined(_WIN32)
        EGL_PLATFORM_ANGLE_TYPE_D3D11_ANGLE,
        EGL_PLATFORM_ANGLE_TYPE_VULKAN_ANGLE,
#else
        EGL_PLATFORM_ANGLE_TYPE_VULKAN_ANGLE,
        EGL_PLATFORM_ANGLE_TYPE_OPENGL_ANGLE,
#endif
        EGL_PLATFORM_ANGLE_TYPE_DEFAULT_ANGLE,
    };
    for (unsigned i = 0; i < G_N_ELEMENTS(backends); i++) {
        /* Read a frame back through a buffer the GPU copies it to: Metal's getBytes: untiles on the CPU row by row. */
        static const char *const metal_on[] = { "copyTextureToBufferForReadOptimization", NULL };
        EGLAttrib attrs[5];
        unsigned n = 0;
        attrs[n++] = EGL_PLATFORM_ANGLE_TYPE_ANGLE;
        attrs[n++] = backends[i];
        if (backends[i] == EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE) {
            attrs[n++] = EGL_FEATURE_OVERRIDES_ENABLED_ANGLE;
            attrs[n++] = (EGLAttrib)metal_on;
        }
        attrs[n] = EGL_NONE;
        EGLDisplay d = get(EGL_PLATFORM_ANGLE_ANGLE, NULL, attrs);
        if (d != EGL_NO_DISPLAY && eglInitialize(d, NULL, NULL)) return d;
    }
    return EGL_NO_DISPLAY;
}

/* Persistent shader/program disk cache via EGL_ANDROID_blob_cache.
 * Enabled only when LTM_ANGLE_CACHE_DIR is set; zero effect when unset. */
#define GLES_ANGLE_BLOB_CACHE_ENV "LTM_ANGLE_CACHE_DIR"
#define GLES_ANGLE_BLOB_CACHE_DEFAULT_MAX_BYTES (64ULL * 1024ULL * 1024ULL)
#define GLES_ANGLE_BLOB_MAGIC 0x4342544cu /* 'LTBC' */
#define GLES_ANGLE_BLOB_VERSION 1u
#define GLES_ANGLE_BLOB_MAX_KEY_BYTES (1u << 20)

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t key_size;
    uint32_t value_size;
    uint64_t checksum; /* FNV-1a 64-bit over key bytes followed by value bytes */
} GLESAngleBlobHeader;

typedef struct {
    char *path;
    uint64_t size;
    int64_t mtime_sec;
    int64_t mtime_nsec;
} GLESAngleBlobEntry;

static GMutex angle_blob_lock;
static char *angle_blob_dir;
static uint64_t angle_blob_max_bytes = GLES_ANGLE_BLOB_CACHE_DEFAULT_MAX_BYTES;
static uint64_t angle_blob_total_bytes;
static bool angle_blob_sized;
static uint64_t angle_blob_tmp_seq;

static uint64_t gles_angle_blob_fnv1a(const uint8_t *data, size_t len, uint64_t hash)
{
    for (size_t i = 0; i < len; i++) {
        hash ^= data[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

static uint64_t gles_angle_blob_checksum(const void *key, size_t key_size,
                                         const void *value, size_t value_size)
{
    uint64_t h = 14695981039346656037ULL;
    h = gles_angle_blob_fnv1a((const uint8_t *)key, key_size, h);
    h = gles_angle_blob_fnv1a((const uint8_t *)value, value_size, h);
    return h;
}

static bool gles_angle_blob_stat_file(const char *path, uint64_t *size,
                                      int64_t *mtime_sec, int64_t *mtime_nsec)
{
#ifdef _WIN32
    GStatBuf st;
    if (g_stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) return false;
    if (size) *size = (uint64_t)st.st_size;
    if (mtime_sec) *mtime_sec = (int64_t)st.st_mtime;
    if (mtime_nsec) *mtime_nsec = 0;
#else
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) return false;
    if (size) *size = (uint64_t)st.st_size;
#if defined(__APPLE__)
    if (mtime_sec) *mtime_sec = (int64_t)st.st_mtimespec.tv_sec;
    if (mtime_nsec) *mtime_nsec = (int64_t)st.st_mtimespec.tv_nsec;
#else
    if (mtime_sec) *mtime_sec = (int64_t)st.st_mtim.tv_sec;
    if (mtime_nsec) *mtime_nsec = (int64_t)st.st_mtim.tv_nsec;
#endif
#endif
    return true;
}

static void gles_angle_blob_touch(const char *path)
{
#ifndef _WIN32
    (void)utimensat(AT_FDCWD, path, NULL, 0);
#else
    (void)path;
#endif
}

static bool gles_angle_blob_replace(const char *tmp_path, const char *dst_path)
{
#ifdef _WIN32
    return MoveFileExA(tmp_path, dst_path, MOVEFILE_REPLACE_EXISTING) != 0;
#else
    return rename(tmp_path, dst_path) == 0;
#endif
}

static bool gles_angle_blob_write_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
#ifdef _WIN32
        int chunk = len > INT_MAX ? INT_MAX : (int)len;
        int n = _write(fd, p, chunk);
#else
        ssize_t n = write(fd, p, len);
#endif
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        p += n;
        len -= (size_t)n;
    }
    return true;
}

static bool gles_angle_blob_read_all(int fd, void *buf, size_t len)
{
    uint8_t *p = (uint8_t *)buf;
    while (len > 0) {
#ifdef _WIN32
        int chunk = len > INT_MAX ? INT_MAX : (int)len;
        int n = _read(fd, p, chunk);
#else
        ssize_t n = read(fd, p, len);
#endif
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        p += n;
        len -= (size_t)n;
    }
    return true;
}

static char *gles_angle_blob_path(const char *dir, const void *key, size_t key_size, char **out_name)
{
    g_autofree char *hex = g_compute_checksum_for_data(G_CHECKSUM_SHA256, (const guchar *)key, (gsize)key_size);
    if (!hex) return NULL;
    char *name = g_strdup_printf("%s.blob", hex);
    char *path = g_build_filename(dir, name, NULL);
    if (out_name) {
        *out_name = name;
    } else {
        g_free(name);
    }
    return path;
}

static gint gles_angle_blob_entry_cmp(gconstpointer a, gconstpointer b)
{
    const GLESAngleBlobEntry *ea = (const GLESAngleBlobEntry *)a;
    const GLESAngleBlobEntry *eb = (const GLESAngleBlobEntry *)b;
    if (ea->mtime_sec != eb->mtime_sec) return ea->mtime_sec < eb->mtime_sec ? -1 : 1;
    if (ea->mtime_nsec != eb->mtime_nsec) return ea->mtime_nsec < eb->mtime_nsec ? -1 : 1;
    return strcmp(ea->path, eb->path);
}

static void gles_angle_blob_scan_locked(void)
{
    uint64_t total = 0;
    GDir *d = g_dir_open(angle_blob_dir, 0, NULL);
    if (d) {
        const char *name;
        while ((name = g_dir_read_name(d)) != NULL) {
            if (!g_str_has_suffix(name, ".blob")) continue;
            g_autofree char *path = g_build_filename(angle_blob_dir, name, NULL);
            uint64_t sz = 0;
            if (gles_angle_blob_stat_file(path, &sz, NULL, NULL)) total += sz;
        }
        g_dir_close(d);
    }
    angle_blob_total_bytes = total;
    angle_blob_sized = true;
}

static void gles_angle_blob_prune_locked(const char *keep_name)
{
    GDir *d = g_dir_open(angle_blob_dir, 0, NULL);
    if (!d) return;
    GArray *entries = g_array_new(FALSE, FALSE, sizeof(GLESAngleBlobEntry));
    uint64_t total = 0;
    int64_t stale_cutoff = (int64_t)(g_get_real_time() / G_USEC_PER_SEC) - 3600;
    const char *name;
    while ((name = g_dir_read_name(d)) != NULL) {
        char *path = g_build_filename(angle_blob_dir, name, NULL);
        uint64_t sz = 0;
        int64_t sec = 0, nsec = 0;
        if (!gles_angle_blob_stat_file(path, &sz, &sec, &nsec)) {
            g_free(path);
            continue;
        }
        if (g_str_has_prefix(name, ".tmp.")) {
            if (sec < stale_cutoff) (void)g_unlink(path);
            g_free(path);
            continue;
        }
        if (!g_str_has_suffix(name, ".blob")) {
            g_free(path);
            continue;
        }
        total += sz;
        if (keep_name && !strcmp(name, keep_name)) {
            g_free(path);
            continue;
        }
        GLESAngleBlobEntry e = { path, sz, sec, nsec };
        g_array_append_val(entries, e);
    }
    g_dir_close(d);
    if (total > angle_blob_max_bytes) {
        uint64_t target = (angle_blob_max_bytes * 3ULL) / 4ULL;
        g_array_sort(entries, gles_angle_blob_entry_cmp);
        for (guint i = 0; i < entries->len && total > target; i++) {
            GLESAngleBlobEntry *e = &g_array_index(entries, GLESAngleBlobEntry, i);
            if (g_unlink(e->path) == 0) {
                total = total >= e->size ? total - e->size : 0;
            }
        }
    }
    for (guint i = 0; i < entries->len; i++) {
        g_free(g_array_index(entries, GLESAngleBlobEntry, i).path);
    }
    g_array_free(entries, TRUE);
    angle_blob_total_bytes = total;
    angle_blob_sized = true;
}

static void gles_angle_blob_set(const void *key, EGLsizeiANDROID key_size,
                                const void *value, EGLsizeiANDROID value_size)
{
    if (!key || !value || key_size <= 0 || value_size <= 0) return;
    if ((uint64_t)key_size > GLES_ANGLE_BLOB_MAX_KEY_BYTES) return;
    g_mutex_lock(&angle_blob_lock);
    if (!angle_blob_dir || !angle_blob_dir[0]) {
        g_mutex_unlock(&angle_blob_lock);
        return;
    }
    uint64_t file_size = sizeof(GLESAngleBlobHeader) + (uint64_t)key_size + (uint64_t)value_size;
    if (file_size > angle_blob_max_bytes || (uint64_t)value_size > UINT32_MAX) {
        g_mutex_unlock(&angle_blob_lock);
        return;
    }
    g_autofree char *dst_name = NULL;
    g_autofree char *dst_path = gles_angle_blob_path(angle_blob_dir, key, (size_t)key_size, &dst_name);
    if (!dst_path) {
        g_mutex_unlock(&angle_blob_lock);
        return;
    }
    int fd = -1;
    g_autofree char *tmp_path = NULL;
    for (int attempt = 0; attempt < 8 && fd < 0; attempt++) {
        g_free(tmp_path);
#ifdef _WIN32
        unsigned long pid = (unsigned long)GetCurrentProcessId();
        tmp_path = g_strdup_printf("%s\\.tmp.%lu.%llu", angle_blob_dir, pid,
                                   (unsigned long long)++angle_blob_tmp_seq);
        fd = _open(tmp_path, _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY, 0600);
#else
        tmp_path = g_strdup_printf("%s/.tmp.%ld.%llu", angle_blob_dir, (long)getpid(),
                                   (unsigned long long)++angle_blob_tmp_seq);
        fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL, 0600);
#endif
        if (fd < 0 && errno != EEXIST) break;
    }
    if (fd < 0) {
        g_mutex_unlock(&angle_blob_lock);
        return;
    }
    GLESAngleBlobHeader hdr = {
        .magic = GLES_ANGLE_BLOB_MAGIC,
        .version = GLES_ANGLE_BLOB_VERSION,
        .key_size = (uint32_t)key_size,
        .value_size = (uint32_t)value_size,
        .checksum = gles_angle_blob_checksum(key, (size_t)key_size, value, (size_t)value_size),
    };
    bool ok = gles_angle_blob_write_all(fd, &hdr, sizeof(hdr)) &&
              gles_angle_blob_write_all(fd, key, (size_t)key_size) &&
              gles_angle_blob_write_all(fd, value, (size_t)value_size);
#ifdef _WIN32
    if (_close(fd) != 0) ok = false;
#else
    if (close(fd) != 0) ok = false;
#endif
    uint64_t old_size = 0;
    if (ok) (void)gles_angle_blob_stat_file(dst_path, &old_size, NULL, NULL);
    if (!ok || !gles_angle_blob_replace(tmp_path, dst_path)) {
        (void)g_unlink(tmp_path);
        g_mutex_unlock(&angle_blob_lock);
        return;
    }
    if (!angle_blob_sized) {
        gles_angle_blob_scan_locked();
    } else {
        angle_blob_total_bytes =
            (angle_blob_total_bytes >= old_size ? angle_blob_total_bytes - old_size : 0) + file_size;
    }
    if (angle_blob_total_bytes > angle_blob_max_bytes) {
        gles_angle_blob_prune_locked(dst_name);
    }
    g_mutex_unlock(&angle_blob_lock);
}

static EGLsizeiANDROID gles_angle_blob_get(const void *key, EGLsizeiANDROID key_size,
                                           void *value, EGLsizeiANDROID value_size)
{
    if (!key || key_size <= 0 || (uint64_t)key_size > GLES_ANGLE_BLOB_MAX_KEY_BYTES) return 0;
    if (value && value_size < 0) return 0;
    g_mutex_lock(&angle_blob_lock);
    if (!angle_blob_dir || !angle_blob_dir[0]) {
        g_mutex_unlock(&angle_blob_lock);
        return 0;
    }
    g_autofree char *path = gles_angle_blob_path(angle_blob_dir, key, (size_t)key_size, NULL);
    uint64_t file_size = 0;
    if (!path || !gles_angle_blob_stat_file(path, &file_size, NULL, NULL)) {
        g_mutex_unlock(&angle_blob_lock);
        return 0;
    }
    uint64_t read_limit = MAX(angle_blob_max_bytes, GLES_ANGLE_BLOB_CACHE_DEFAULT_MAX_BYTES);
    if (file_size < sizeof(GLESAngleBlobHeader) || file_size > read_limit) {
        (void)g_unlink(path);
        if (angle_blob_sized) {
            angle_blob_total_bytes = angle_blob_total_bytes >= file_size ? angle_blob_total_bytes - file_size : 0;
        }
        g_mutex_unlock(&angle_blob_lock);
        return 0;
    }
#ifdef _WIN32
    int fd = _open(path, _O_RDONLY | _O_BINARY);
#else
    int fd = open(path, O_RDONLY);
#endif
    if (fd < 0) {
        g_mutex_unlock(&angle_blob_lock);
        return 0;
    }
    GLESAngleBlobHeader hdr;
    bool valid = gles_angle_blob_read_all(fd, &hdr, sizeof(hdr)) &&
                 hdr.magic == GLES_ANGLE_BLOB_MAGIC &&
                 hdr.version == GLES_ANGLE_BLOB_VERSION &&
                 hdr.key_size == (uint32_t)key_size &&
                 hdr.value_size > 0 &&
                 sizeof(hdr) + (uint64_t)hdr.key_size + (uint64_t)hdr.value_size == file_size;
    g_autofree uint8_t *payload = NULL;
    if (valid) {
        size_t payload_size = (size_t)hdr.key_size + (size_t)hdr.value_size;
        payload = g_malloc(payload_size);
        valid = gles_angle_blob_read_all(fd, payload, payload_size) &&
                memcmp(payload, key, hdr.key_size) == 0 &&
                gles_angle_blob_checksum(payload, hdr.key_size, payload + hdr.key_size, hdr.value_size) == hdr.checksum;
    }
#ifdef _WIN32
    _close(fd);
#else
    close(fd);
#endif
    if (!valid) {
        (void)g_unlink(path);
        if (angle_blob_sized) {
            angle_blob_total_bytes = angle_blob_total_bytes >= file_size ? angle_blob_total_bytes - file_size : 0;
        }
        g_mutex_unlock(&angle_blob_lock);
        return 0;
    }
    if (value && value_size >= (EGLsizeiANDROID)hdr.value_size) {
        memcpy(value, payload + hdr.key_size, hdr.value_size);
        gles_angle_blob_touch(path);
    }
    EGLsizeiANDROID ret = (EGLsizeiANDROID)hdr.value_size;
    g_mutex_unlock(&angle_blob_lock);
    return ret;
}

static bool gles_angle_blob_cache_configure(const char *dir, uint64_t max_bytes)
{
    g_mutex_lock(&angle_blob_lock);
    g_clear_pointer(&angle_blob_dir, g_free);
    angle_blob_total_bytes = 0;
    angle_blob_sized = false;
    angle_blob_max_bytes = max_bytes ? max_bytes : GLES_ANGLE_BLOB_CACHE_DEFAULT_MAX_BYTES;
    if (!dir || !dir[0]) {
        g_mutex_unlock(&angle_blob_lock);
        return false;
    }
    if (g_mkdir_with_parents(dir, 0700) != 0) {
        fprintf(stderr, "[gles-angle] blob cache dir %s unavailable: %s\n", dir, g_strerror(errno));
        g_mutex_unlock(&angle_blob_lock);
        return false;
    }
    angle_blob_dir = g_strdup(dir);
    g_mutex_unlock(&angle_blob_lock);
    return true;
}

static void gles_angle_blob_cache_attach(EGLDisplay dpy)
{
    const char *dir = getenv(GLES_ANGLE_BLOB_CACHE_ENV);
    if (!gles_angle_blob_cache_configure(dir, GLES_ANGLE_BLOB_CACHE_DEFAULT_MAX_BYTES)) {
        return;
    }
    PFNEGLSETBLOBCACHEFUNCSANDROIDPROC set_funcs =
        (PFNEGLSETBLOBCACHEFUNCSANDROIDPROC)eglGetProcAddress("eglSetBlobCacheFuncsANDROID");
    if (!set_funcs) {
        gles_angle_blob_cache_configure(NULL, GLES_ANGLE_BLOB_CACHE_DEFAULT_MAX_BYTES);
        return;
    }
    set_funcs(dpy, gles_angle_blob_set, gles_angle_blob_get);
}

static bool gles_angle_create(CGLContextObj share, bool es2, CGLContextObj *out)
{
    if (!gles_angle_load()) return false;
    if (angle_display == EGL_NO_DISPLAY) {
        PFNEGLGETPLATFORMDISPLAYPROC get = (void *)eglGetProcAddress("eglGetPlatformDisplay");
        EGLint ca[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES_BIT | EGL_OPENGL_ES2_BIT,
                       EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
        EGLint count;
        if (!get) return false;
        angle_display = gles_angle_open_display(get);
        if (angle_display == EGL_NO_DISPLAY ||
            !eglBindAPI(EGL_OPENGL_ES_API) || !eglChooseConfig(angle_display, ca, &angle_config, 1, &count) || !count) {
            angle_display = EGL_NO_DISPLAY;
            return false;
        }
        gles_angle_blob_cache_attach(angle_display);
    }
    EGLint ctx[] = {EGL_CONTEXT_CLIENT_VERSION, es2 ? 3 : 1, EGL_NONE};
    EGLint surface[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
    CGLContextObj c = g_new0(struct GLESAngleContext, 1);
    c->refs = 1;
    c->es2 = es2;
    c->line_width = 1.0f;
    c->logic_op = GL_COPY;
    c->has_native_logic_op = -1;
    c->rect_size = share ? g_hash_table_ref(share->rect_size) : g_hash_table_new(g_direct_hash, g_direct_equal);
    c->tex_meta = share ? g_hash_table_ref(share->tex_meta)
                        : g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
    c->context = eglCreateContext(angle_display, angle_config, share ? share->context : EGL_NO_CONTEXT, ctx);
    if (c->context != EGL_NO_CONTEXT && es2) {
        c->es3 = true;
    } else if (c->context == EGL_NO_CONTEXT && es2) {
        ctx[1] = 2;
        c->context = eglCreateContext(angle_display, angle_config, share ? share->context : EGL_NO_CONTEXT, ctx);
    }
    c->surface = eglCreatePbufferSurface(angle_display, angle_config, surface);
    if (c->context == EGL_NO_CONTEXT || c->surface == EGL_NO_SURFACE) {
        if (c->context != EGL_NO_CONTEXT) eglDestroyContext(angle_display, c->context);
        if (c->surface != EGL_NO_SURFACE) eglDestroySurface(angle_display, c->surface);
        g_hash_table_unref(c->rect_size);
        g_hash_table_unref(c->tex_meta);
        g_free(c);
        return false;
    }
    *out = c;
    return true;
}
/* A context stays current on the vCPU thread that used it: releasing one commits its command buffer and waits for it
 * to be scheduled (ContextMtl::onUnMakeCurrent), which cost most of a frame when every guest trap ended with it.
 * EGL lets one thread at a time have a context, so another thread asks the holder to let go first. */
#ifdef RUN_ON_CPU_NULL
static CPUState *angle_holder;
static bool angle_asked;

static void gles_angle_let_go(CPUState *cpu, run_on_cpu_data data)
{
    if (!angle_current) {
        return;
    }
    eglMakeCurrent(angle_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    angle_current = NULL;
    angle_holder = NULL;
    angle_asked = false;
}

/* Whether this thread may use a context now. A vCPU must not wait here for another's: that one may itself be waiting
 * for every vCPU to stop (start_exclusive / async_safe_run_on_cpu). It is asked to let go, and this vCPU exits its
 * loop so exclusive work can proceed and retakes the trap (qc_handle_gles). */
static bool gles_angle_claim(void)
{
    if (angle_current || !angle_holder) {
        return true;
    }
    if (!angle_asked) {
        angle_asked = true;
        async_run_on_cpu(angle_holder, gles_angle_let_go, RUN_ON_CPU_NULL);
    }
    return false;
}

static int CGLSetCurrentContext(CGLContextObj c)
{
    if (angle_current == c) {
        return 0;
    }
    while (!angle_current && angle_holder) {
        /* vCPUs claim before entering here (qc_handle_gles); only the main thread waits (snapshot, reset). */
        g_assert(!current_cpu);
        run_on_cpu(angle_holder, gles_angle_let_go, RUN_ON_CPU_NULL);
    }
    if (!eglMakeCurrent(angle_display, c ? c->surface : EGL_NO_SURFACE,
                        c ? c->surface : EGL_NO_SURFACE, c ? c->context : EGL_NO_CONTEXT)) {
        return -1;
    }
    angle_current = c;
    angle_holder = c ? current_cpu : NULL;
    angle_asked = false;
    return 0;
}
#else
static bool gles_angle_claim(void) { return true; }
static int CGLSetCurrentContext(CGLContextObj c)
{
    if (angle_current == c) return 0;
    if (!eglMakeCurrent(angle_display, c ? c->surface : EGL_NO_SURFACE,
                        c ? c->surface : EGL_NO_SURFACE, c ? c->context : EGL_NO_CONTEXT)) return -1;
    angle_current = c;
    return 0;
}
#endif
static CGLContextObj CGLRetainContext(CGLContextObj c) { c->refs++; return c; }
static void CGLReleaseContext(CGLContextObj c)
{
    if (--c->refs) return;
    gles_angle_draw_cleanup(c);
    if (angle_current == c) CGLSetCurrentContext(NULL);
    eglDestroyContext(angle_display, c->context);
    eglDestroySurface(angle_display, c->surface);
    g_free(c->unpack_buf);
    g_hash_table_unref(c->rect_size);
    g_hash_table_unref(c->tex_meta);
    g_free(c);
}

/* Desktop clip-plane setters receive doubles reconstructed from guest floats. */
static void gles_angle_clip_plane(GLenum plane, const double *value)
{
    GLfloat f[4] = {value[0], value[1], value[2], value[3]};
    glClipPlanef(plane, f);
}
#define glClipPlane gles_angle_clip_plane

/* ES stores an unsized image in its own format (and BGRA texels only in BGRA storage,
 * EXT_texture_format_BGRA8888), where the executor names the desktop's RGBA storage for any of
 * them. Each samples as it did from RGBA storage: RGB and luminance with alpha 1, alpha as (0, 0, 0, a). */
/* ES 1.1 has no GL_UNPACK_ROW_LENGTH, and ANGLE refuses it in an ES1 context, where the bridge sets it around every
 * upload (gles_unpack_apply, gles_unpack_tight). An ES1 context keeps the row length itself, and an upload with one
 * longer than the image is repacked into tight rows first (the bridge sets GL_UNPACK_ALIGNMENT 1 with a row length,
 * gles_unpack_layout). */
static void gles_angle_PixelStorei(GLenum pname, GLint value)
{
    if (pname == GL_UNPACK_ROW_LENGTH && angle_current && !angle_current->es2) {
        angle_current->row_length = value;
        return;
    }
    glPixelStorei(pname, value);
}
#undef glPixelStorei
#define glPixelStorei gles_angle_PixelStorei

/* Bytes in a texel of an ES upload, 0 for anything else. */
static size_t gles_angle_texel_bytes(GLenum fmt, GLenum type)
{
    size_t n = fmt == GL_RGBA || fmt == GL_BGRA_EXT ? 4 : fmt == GL_RGB ? 3 : fmt == GL_LUMINANCE_ALPHA ? 2 :
               fmt == GL_ALPHA || fmt == GL_LUMINANCE ? 1 : 0;
    switch (type) {
    case GL_UNSIGNED_BYTE: return n;
    case GL_UNSIGNED_SHORT_5_6_5: case GL_UNSIGNED_SHORT_4_4_4_4: case GL_UNSIGNED_SHORT_5_5_5_1: return 2;
    case 0x8D61 /* GL_HALF_FLOAT_OES */: case GL_HALF_FLOAT: return n * 2;
    case GL_FLOAT: return n * 4;
    default: return 0;
    }
}

/* PIXELS as tight rows, in angle_current's reusable scratch buffer, where an ES1 context's row length says they aren't. */
static const void *gles_angle_unpack(GLsizei w, GLsizei h, GLenum fmt, GLenum type, const void *pixels)
{
    size_t bpp = gles_angle_texel_bytes(fmt, type);
    GLint rl = angle_current && !angle_current->es2 ? angle_current->row_length : 0;
    if (!pixels || w <= 0 || h <= 0 || rl <= w || !bpp) return pixels;
    size_t need = (size_t)w * h * bpp;
    if (need > angle_current->unpack_cap) {
        angle_current->unpack_buf = g_realloc(angle_current->unpack_buf, need);
        angle_current->unpack_cap = need;
    }
    uint8_t *dst = angle_current->unpack_buf;
    for (GLsizei y = 0; y < h; y++) {
        memcpy(dst + (size_t)y * w * bpp, (const uint8_t *)pixels + (size_t)y * rl * bpp, (size_t)w * bpp);
    }
    return dst;
}

static GLint gles_angle_effective_ifmt(GLint ifmt, GLenum fmt)
{
    if (ifmt == GL_RGBA && (fmt == GL_BGRA_EXT || fmt == GL_RGB || fmt == GL_ALPHA ||
                            fmt == GL_LUMINANCE || fmt == GL_LUMINANCE_ALPHA)) {
        return (GLint)fmt;
    }
    return ifmt;
}

static void gles_angle_tex_image_2d(GLenum target, GLint level, GLint ifmt, GLsizei w, GLsizei h,
                                    GLint border, GLenum fmt, GLenum type, const void *pixels)
{
    ifmt = gles_angle_effective_ifmt(ifmt, fmt);
    glTexImage2D(target, level, ifmt, w, h, border, fmt, type, gles_angle_unpack(w, h, fmt, type, pixels));
}
#undef glTexImage2D
#define glTexImage2D gles_angle_tex_image_2d

static void gles_angle_tex_meta_gen_mips(GLuint name, GLsizei w, GLsizei h, GLint ifmt, GLint max_level)
{
    if (!angle_current || !name || w <= 0 || h <= 0) return;
    if (max_level > 12) max_level = 12;
    GLint lvl = 1;
    while ((w > 1 || h > 1) && lvl <= max_level) {
        w = MAX(w / 2, 1);
        h = MAX(h / 2, 1);
        GLESAngleTexMeta *m = g_new(GLESAngleTexMeta, 1);
        m->w = w; m->h = h; m->ifmt = ifmt;
        g_hash_table_replace(angle_current->tex_meta, gles_level_key(name, lvl), m);
        lvl++;
    }
    for (; lvl < 13; lvl++) {
        g_hash_table_remove(angle_current->tex_meta, gles_level_key(name, lvl));
    }
}

/* The framebuffer objects are OES_framebuffer_object in an ES1 context and core in an ES 2.0 one,
 * and ANGLE takes each name only where it belongs. */
static bool gles_angle_es2(void) { return angle_current && angle_current->es2; }
static bool gles_angle_es3(void) { return angle_current && angle_current->es3; }
#define gles_fixed_host() (!gles_angle_es2())
static GLboolean gles_angle_IsFramebuffer(GLuint a) { return gles_angle_es2() ? glIsFramebuffer(a) : glIsFramebufferOES(a); }
static GLboolean gles_angle_IsRenderbuffer(GLuint a) { return gles_angle_es2() ? glIsRenderbuffer(a) : glIsRenderbufferOES(a); }
static void gles_angle_GenerateMipmap(GLenum a)
{
    if (gles_angle_es2()) glGenerateMipmap(a); else glGenerateMipmapOES(a);
    if (a == GL_TEXTURE_2D && angle_current) {
        GLint bound = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
        GLESAngleTexMeta *m = bound
            ? g_hash_table_lookup(angle_current->tex_meta, gles_level_key((GLuint)bound, 0))
            : NULL;
        if (m && m->w > 0 && m->h > 0) {
            GLint max_lvl = 12;
            if (angle_current->es2) {
                glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, &max_lvl);
                if (max_lvl < 0) max_lvl = 0;
            }
            gles_angle_tex_meta_gen_mips((GLuint)bound, m->w, m->h, m->ifmt, max_lvl);
        }
    }
}
static void gles_angle_GenFramebuffers(GLsizei a, GLuint *b) { if (gles_angle_es2()) glGenFramebuffers(a, b); else glGenFramebuffersOES(a, b); }
static void gles_angle_BindFramebuffer(GLenum a, GLuint b) { if (gles_angle_es2()) glBindFramebuffer(a, b); else glBindFramebufferOES(a, b); }
static void gles_angle_FramebufferTexture2D(GLenum a, GLenum b, GLenum c, GLuint d, GLint e)
{
    if (c == 0x84F5) c = GL_TEXTURE_2D;         /* GL_TEXTURE_RECTANGLE: a 2D texture here (below) */
    if (gles_angle_es2()) glFramebufferTexture2D(a, b, c, d, e); else glFramebufferTexture2DOES(a, b, c, d, e);
}
static void gles_angle_GenRenderbuffers(GLsizei a, GLuint *b) { if (gles_angle_es2()) glGenRenderbuffers(a, b); else glGenRenderbuffersOES(a, b); }
static void gles_angle_BindRenderbuffer(GLenum a, GLuint b) { if (gles_angle_es2()) glBindRenderbuffer(a, b); else glBindRenderbufferOES(a, b); }
static void gles_angle_RenderbufferStorage(GLenum a, GLenum b, GLsizei c, GLsizei d) { if (gles_angle_es2()) glRenderbufferStorage(a, b, c, d); else glRenderbufferStorageOES(a, b, c, d); }
static void gles_angle_FramebufferRenderbuffer(GLenum a, GLenum b, GLenum c, GLuint d) { if (gles_angle_es2()) glFramebufferRenderbuffer(a, b, c, d); else glFramebufferRenderbufferOES(a, b, c, d); }
static GLenum gles_angle_CheckFramebufferStatus(GLenum a) { return gles_angle_es2() ? glCheckFramebufferStatus(a) : glCheckFramebufferStatusOES(a); }
static void gles_angle_DeleteFramebuffers(GLsizei a, const GLuint *b) { if (gles_angle_es2()) glDeleteFramebuffers(a, b); else glDeleteFramebuffersOES(a, b); }
static void gles_angle_DeleteRenderbuffers(GLsizei a, const GLuint *b) { if (gles_angle_es2()) glDeleteRenderbuffers(a, b); else glDeleteRenderbuffersOES(a, b); }
static void gles_angle_GetRenderbufferParameteriv(GLenum a, GLenum b, GLint *c) { if (gles_angle_es2()) glGetRenderbufferParameteriv(a, b, c); else glGetRenderbufferParameterivOES(a, b, c); }
static void gles_angle_GetFramebufferAttachmentParameteriv(GLenum a, GLenum b, GLenum c, GLint *d) { if (gles_angle_es2()) glGetFramebufferAttachmentParameteriv(a, b, c, d); else glGetFramebufferAttachmentParameterivOES(a, b, c, d); }
#undef glIsFramebufferOES
#define glIsFramebufferOES gles_angle_IsFramebuffer
#undef glIsRenderbufferOES
#define glIsRenderbufferOES gles_angle_IsRenderbuffer
#undef glGenerateMipmapOES
#define glGenerateMipmapOES gles_angle_GenerateMipmap
#undef glGenFramebuffersOES
#define glGenFramebuffersOES gles_angle_GenFramebuffers
#undef glBindFramebufferOES
#define glBindFramebufferOES gles_angle_BindFramebuffer
#undef glFramebufferTexture2DOES
#define glFramebufferTexture2DOES gles_angle_FramebufferTexture2D
#undef glGenRenderbuffersOES
#define glGenRenderbuffersOES gles_angle_GenRenderbuffers
#undef glBindRenderbufferOES
#define glBindRenderbufferOES gles_angle_BindRenderbuffer
#undef glRenderbufferStorageOES
#define glRenderbufferStorageOES gles_angle_RenderbufferStorage
#undef glFramebufferRenderbufferOES
#define glFramebufferRenderbufferOES gles_angle_FramebufferRenderbuffer
#undef glCheckFramebufferStatusOES
#define glCheckFramebufferStatusOES gles_angle_CheckFramebufferStatus
#undef glDeleteFramebuffersOES
#define glDeleteFramebuffersOES gles_angle_DeleteFramebuffers
#undef glDeleteRenderbuffersOES
#define glDeleteRenderbuffersOES gles_angle_DeleteRenderbuffers
#undef glGetRenderbufferParameterivOES
#define glGetRenderbufferParameterivOES gles_angle_GetRenderbufferParameteriv
#undef glGetFramebufferAttachmentParameterivOES
#define glGetFramebufferAttachmentParameterivOES gles_angle_GetFramebufferAttachmentParameteriv

static void gles_angle_get_clip_plane(GLenum plane, double *value)
{
    GLfloat f[4];
    glGetClipPlanef(plane, f);
    for (unsigned i = 0; i < 4; i++) value[i] = f[i];
}
#define glGetClipPlane gles_angle_get_clip_plane

/* APPLE_fence is NV_fence with every fence set to "all completed". An object other than a fence
 * is never pending: the executor copies the guest's texels and arrays into the host at each call,
 * so the guest may always reuse the memory it named. */
#define GL_FENCE_APPLE 0x8A0B
#define glGenFencesAPPLE glGenFencesNV
#define glDeleteFencesAPPLE glDeleteFencesNV
#define glSetFenceAPPLE(fence) glSetFenceNV(fence, GL_ALL_COMPLETED_NV)
#define glIsFenceAPPLE glIsFenceNV
#define glTestFenceAPPLE glTestFenceNV
#define glFinishFenceAPPLE glFinishFenceNV
static GLboolean glTestObjectAPPLE(GLenum object, GLuint name)
{
    return object == GL_FENCE_APPLE ? glTestFenceNV(name) : GL_TRUE;
}
static void glFinishObjectAPPLE(GLenum object, GLint name)
{
    if (object == GL_FENCE_APPLE) glFinishFenceNV(name);
}

/*
 * GL_TEXTURE_RECTANGLE (APPLE/ARB_texture_rectangle), which 2.x and 3.x CoreAnimation composites with
 * (contrib/it-gles/gles1x.c offers it) and the executor binds surfaces at, and which ES has no target for.
 * A rectangle texture is a 2D one: its binding and enable are the context's own, per unit, and an
 * operation on the target runs on that texture bound at 2D for the call. Defaults are a rectangle's
 * (linear, clamped, no mipmaps). A draw samples each unit's rectangle where it is on, as desktop GL
 * prefers it to 2D, with the texture matrix scaled by 1/width and 1/height, since rectangle coordinates
 * are texels: the matrix and the unit's 2D binding and enable are put back after.
 */
#define GL_TEXTURE_RECTANGLE_ARB 0x84F5
#define GL_TEXTURE_BINDING_RECTANGLE_ARB 0x84F6
#define GL_MAX_RECTANGLE_TEXTURE_SIZE_ARB 0x84F8
static unsigned gles_angle_unit(void)
{
    return angle_current ? angle_current->active_unit : 0;
}
static void gles_angle_ActiveTexture(GLenum texture)
{
    glActiveTexture(texture);
    if (angle_current && texture >= GL_TEXTURE0 && texture < GL_TEXTURE0 + G_N_ELEMENTS(angle_current->rect)) {
        angle_current->active_unit = (uint8_t)(texture - GL_TEXTURE0);
    }
}
/* The current unit's rectangle texture at GL_TEXTURE_2D; the 2D binding it replaced. */
static GLint gles_angle_rect_begin(void)
{
    GLint old = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &old);
    glBindTexture(GL_TEXTURE_2D, angle_current->rect[gles_angle_unit()]);
    return old;
}
static void gles_angle_BindTexture(GLenum target, GLuint name)
{
    if (target != GL_TEXTURE_RECTANGLE_ARB || !angle_current) {
        glBindTexture(target, name);
        return;
    }
    bool created = name && !glIsTexture(name);
    angle_current->rect[gles_angle_unit()] = name;
    if (created) {
        GLint old = gles_angle_rect_begin();
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindTexture(GL_TEXTURE_2D, old);
    }
}
static void gles_angle_DeleteTextures(GLsizei n, const GLuint *names)
{
    for (GLsizei i = 0; angle_current && i < n; i++) {
        for (unsigned u = 0; u < G_N_ELEMENTS(angle_current->rect); u++) {
            if (angle_current->rect[u] == names[i]) angle_current->rect[u] = 0;
        }
        g_hash_table_remove(angle_current->rect_size, GUINT_TO_POINTER(names[i]));
        for (unsigned lvl = 0; lvl < 13; lvl++) {
            g_hash_table_remove(angle_current->tex_meta, gles_level_key(names[i], lvl));
        }
    }
    glDeleteTextures(n, names);
}
static void gles_angle_Enable(GLenum cap)
{
    if (cap == GL_TEXTURE_RECTANGLE_ARB && angle_current) {
        unsigned u = gles_angle_unit();
        angle_current->rect_on[u] = true;
        angle_current->rect_on_mask |= (uint8_t)(1u << u);
        return;
    }
    if (angle_current) {
        if (cap == GL_LINE_SMOOTH) angle_current->line_smooth = true;
        else if (cap == GL_COLOR_LOGIC_OP) angle_current->logic_op_on = true;
    }
    glEnable(cap);
}
static void gles_angle_Disable(GLenum cap)
{
    if (cap == GL_TEXTURE_RECTANGLE_ARB && angle_current) {
        unsigned u = gles_angle_unit();
        angle_current->rect_on[u] = false;
        angle_current->rect_on_mask &= (uint8_t)~(1u << u);
        return;
    }
    if (angle_current) {
        if (cap == GL_LINE_SMOOTH) angle_current->line_smooth = false;
        else if (cap == GL_COLOR_LOGIC_OP) angle_current->logic_op_on = false;
    }
    glDisable(cap);
}
static void gles_angle_LineWidth(GLfloat width)
{
    if (angle_current && width > 0.0f) {
        angle_current->line_width = width;
    }
    glLineWidth(width);
}
static void gles_angle_LogicOp(GLenum opcode)
{
    if (angle_current && opcode >= GL_CLEAR && opcode <= GL_SET) {
        angle_current->logic_op = opcode;
    }
    glLogicOp(opcode);
}
static void gles_angle_ClientActiveTexture(GLenum texture)
{
    if (angle_current && texture >= GL_TEXTURE0 && texture < GL_TEXTURE0 + 4) {
        angle_current->es1_client_unit = (uint8_t)(texture - GL_TEXTURE0);
    }
    glClientActiveTexture(texture);
}
static void gles_angle_EnableClientState(GLenum array)
{
    if (angle_current) {
        switch (array) {
        case GL_VERTEX_ARRAY: angle_current->es1_vertex.enabled = true; break;
        case GL_COLOR_ARRAY: angle_current->es1_color.enabled = true; break;
        case GL_NORMAL_ARRAY: angle_current->es1_normal.enabled = true; break;
        case GL_TEXTURE_COORD_ARRAY:
            angle_current->es1_tex[angle_current->es1_client_unit].enabled = true;
            break;
        default: break;
        }
    }
    glEnableClientState(array);
}
static void gles_angle_DisableClientState(GLenum array)
{
    if (angle_current) {
        switch (array) {
        case GL_VERTEX_ARRAY: angle_current->es1_vertex.enabled = false; break;
        case GL_COLOR_ARRAY: angle_current->es1_color.enabled = false; break;
        case GL_NORMAL_ARRAY: angle_current->es1_normal.enabled = false; break;
        case GL_TEXTURE_COORD_ARRAY:
            angle_current->es1_tex[angle_current->es1_client_unit].enabled = false;
            break;
        default: break;
        }
    }
    glDisableClientState(array);
}
static void gles_angle_VertexPointer(GLint size, GLenum type, GLsizei stride, const void *ptr)
{
    if (angle_current) {
        angle_current->es1_vertex.size = size;
        angle_current->es1_vertex.type = type;
        angle_current->es1_vertex.stride = stride;
        angle_current->es1_vertex.ptr = ptr;
    }
    glVertexPointer(size, type, stride, ptr);
}
static void gles_angle_ColorPointer(GLint size, GLenum type, GLsizei stride, const void *ptr)
{
    if (angle_current) {
        angle_current->es1_color.size = size;
        angle_current->es1_color.type = type;
        angle_current->es1_color.stride = stride;
        angle_current->es1_color.ptr = ptr;
    }
    glColorPointer(size, type, stride, ptr);
}
static void gles_angle_NormalPointer(GLenum type, GLsizei stride, const void *ptr)
{
    if (angle_current) {
        angle_current->es1_normal.size = 3;
        angle_current->es1_normal.type = type;
        angle_current->es1_normal.stride = stride;
        angle_current->es1_normal.ptr = ptr;
    }
    glNormalPointer(type, stride, ptr);
}
static void gles_angle_TexCoordPointer(GLint size, GLenum type, GLsizei stride, const void *ptr)
{
    if (angle_current) {
        GLESAngleArray *t = &angle_current->es1_tex[angle_current->es1_client_unit];
        t->size = size;
        t->type = type;
        t->stride = stride;
        t->ptr = ptr;
    }
    glTexCoordPointer(size, type, stride, ptr);
}
static void gles_angle_VertexAttribPointer(GLuint index, GLint size, GLenum type,
                                           GLboolean normalized, GLsizei stride, const void *ptr)
{
    if (angle_current && index < 16) {
        angle_current->es2_attr[index].size = size;
        angle_current->es2_attr[index].type = type;
        angle_current->es2_attr[index].normalized = normalized;
        angle_current->es2_attr[index].stride = stride;
        angle_current->es2_attr[index].ptr = ptr;
    }
    glVertexAttribPointer(index, size, type, normalized, stride, ptr);
}
static void gles_angle_EnableVertexAttribArray(GLuint index)
{
    if (angle_current && index < 16) {
        angle_current->es2_attr[index].enabled = true;
    }
    glEnableVertexAttribArray(index);
}
static void gles_angle_DisableVertexAttribArray(GLuint index)
{
    if (angle_current && index < 16) {
        angle_current->es2_attr[index].enabled = false;
    }
    glDisableVertexAttribArray(index);
}
static void gles_angle_UseProgram(GLuint program)
{
    if (angle_current) {
        angle_current->cur_program = program;
    }
    glUseProgram(program);
}
static void gles_angle_DeleteProgram(GLuint program)
{
    gles_angle_line_prog_invalidate(program);
    if (angle_current && angle_current->cur_program == program) {
        angle_current->cur_program = 0;
    }
    glDeleteProgram(program);
}
static void gles_angle_LinkProgram(GLuint program)
{
    gles_angle_line_prog_invalidate(program);
    glLinkProgram(program);
}
static GLboolean gles_angle_IsEnabled(GLenum cap)
{
    if (cap == GL_TEXTURE_RECTANGLE_ARB && angle_current) return angle_current->rect_on[gles_angle_unit()];
    return glIsEnabled(cap);
}
/* The rectangle queries, or false for any other name. */
static bool gles_angle_rect_get(GLenum pname, GLint *v)
{
    if (!angle_current) return false;
    switch (pname) {
    case GL_TEXTURE_RECTANGLE_ARB: *v = angle_current->rect_on[gles_angle_unit()]; return true;
    case GL_TEXTURE_BINDING_RECTANGLE_ARB: *v = angle_current->rect[gles_angle_unit()]; return true;
    case GL_MAX_RECTANGLE_TEXTURE_SIZE_ARB: glGetIntegerv(GL_MAX_TEXTURE_SIZE, v); return true;
    default: return false;
    }
}
static void gles_angle_GetIntegerv(GLenum pname, GLint *v)
{
    if (gles_angle_rect_get(pname, v)) return;
    glGetIntegerv(pname, v);
    if (angle_current && (pname == GL_ALIASED_LINE_WIDTH_RANGE ||
                          (!angle_current->es2 && pname == GL_SMOOTH_LINE_WIDTH_RANGE))) {
        if (v[1] < 64) v[1] = 64;
    }
}
static void gles_angle_GetFloatv(GLenum pname, GLfloat *v)
{
    GLint i;
    if (gles_angle_rect_get(pname, &i)) { *v = i; return; }
    glGetFloatv(pname, v);
    if (angle_current && (pname == GL_ALIASED_LINE_WIDTH_RANGE ||
                          (!angle_current->es2 && pname == GL_SMOOTH_LINE_WIDTH_RANGE))) {
        if (v[1] < 64.0f) v[1] = 64.0f;
    }
}
static void gles_angle_GetBooleanv(GLenum pname, GLboolean *v)
{
    GLint i;
    if (gles_angle_rect_get(pname, &i)) *v = i != 0;
    else glGetBooleanv(pname, v);
}
/* CALL with the rectangle target at 2D, or as it is. */
#define GLES_ANGLE_ON_RECT(target, call) do {                       \
        if ((target) == GL_TEXTURE_RECTANGLE_ARB && angle_current) {  \
            GLint old_ = gles_angle_rect_begin();                     \
            GLenum t_ = GL_TEXTURE_2D;                                \
            call;                                                     \
            glBindTexture(GL_TEXTURE_2D, old_);                       \
        } else {                                                      \
            GLenum t_ = (target);                                     \
            call;                                                     \
        }                                                             \
    } while (0)
static GLuint gles_angle_tex_meta_set(GLenum target, GLint level, GLsizei w, GLsizei h, GLint ifmt)
{
    if (!angle_current || level < 0 || level >= 13) return 0;
    if (target != GL_TEXTURE_2D && target != GL_TEXTURE_RECTANGLE_ARB) return 0;
    GLuint name = 0;
    if (target == GL_TEXTURE_RECTANGLE_ARB) {
        name = angle_current->rect[gles_angle_unit()];
    } else {
        GLint bound = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
        name = (GLuint)bound;
    }
    if (!name) return 0;
    if (w <= 0 || h <= 0) {
        g_hash_table_remove(angle_current->tex_meta, gles_level_key(name, level));
        return name;
    }
    GLESAngleTexMeta *m = g_new(GLESAngleTexMeta, 1);
    m->w = w; m->h = h; m->ifmt = ifmt;
    g_hash_table_replace(angle_current->tex_meta, gles_level_key(name, level), m);
    return name;
}
static void gles_angle_tex_meta_es1_auto_mip(GLenum target, GLint level, GLuint name,
                                             GLsizei w, GLsizei h, GLint ifmt)
{
    if (target != GL_TEXTURE_2D || level != 0 || !name || w <= 0 || h <= 0 ||
        !angle_current || angle_current->es2) {
        return;
    }
    GLint gen = 0;
    glGetTexParameteriv(GL_TEXTURE_2D, GL_GENERATE_MIPMAP, &gen);
    if (gen) {
        gles_angle_tex_meta_gen_mips(name, w, h, ifmt, 12);
    }
}
static void gles_angle_rect_sized(GLenum target, GLint level, GLsizei w, GLsizei h)
{
    if (target == GL_TEXTURE_RECTANGLE_ARB && !level && angle_current) {
        GLuint name = angle_current->rect[gles_angle_unit()];
        g_hash_table_insert(angle_current->rect_size, GUINT_TO_POINTER(name),
                            GUINT_TO_POINTER((unsigned)w << 16 | (unsigned)h));
    }
}
static void gles_angle_TexImage2D(GLenum target, GLint level, GLint ifmt, GLsizei w, GLsizei h,
                                  GLint border, GLenum fmt, GLenum type, const void *pixels)
{
    GLint eff_ifmt = gles_angle_effective_ifmt(ifmt, fmt);
    gles_angle_rect_sized(target, level, w, h);
    GLuint name = gles_angle_tex_meta_set(target, level, w, h, eff_ifmt);
    GLES_ANGLE_ON_RECT(target, gles_angle_tex_image_2d(t_, level, eff_ifmt, w, h, border, fmt, type, pixels));
    gles_angle_tex_meta_es1_auto_mip(target, level, name, w, h, eff_ifmt);
}
static void gles_angle_TexSubImage2D(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h,
                                     GLenum fmt, GLenum type, const void *pixels)
{
    const void *px = gles_angle_unpack(w, h, fmt, type, pixels);
    GLES_ANGLE_ON_RECT(target, glTexSubImage2D(t_, level, x, y, w, h, fmt, type, px));
}
static void gles_angle_CopyTexImage2D(GLenum target, GLint level, GLenum ifmt, GLint x, GLint y,
                                      GLsizei w, GLsizei h, GLint border)
{
    gles_angle_rect_sized(target, level, w, h);
    GLuint name = gles_angle_tex_meta_set(target, level, w, h, (GLint)ifmt);
    GLES_ANGLE_ON_RECT(target, glCopyTexImage2D(t_, level, ifmt, x, y, w, h, border));
    gles_angle_tex_meta_es1_auto_mip(target, level, name, w, h, (GLint)ifmt);
}
static void gles_angle_CopyTexSubImage2D(GLenum target, GLint level, GLint xo, GLint yo, GLint x, GLint y,
                                         GLsizei w, GLsizei h)
{
    GLES_ANGLE_ON_RECT(target, glCopyTexSubImage2D(t_, level, xo, yo, x, y, w, h));
}
/* GL_TEXTURE_MAX_LEVEL, which gles-host.c caps for desktop GL. ES 1.1 has none and needs none: an ES1 context
 * disables an incomplete texture's unit, as the devices did. There it is dropped and reads as GL's default, 1000.
 * shortcut: a guest's own APPLE_texture_max_level in an ES1 context is lost, keep it per texture should an app need
 * it. */
static bool gles_angle_es1_max_level(GLenum p) { return p == GL_TEXTURE_MAX_LEVEL && angle_current && !angle_current->es2; }
static void gles_angle_TexParameteri(GLenum target, GLenum p, GLint v)
{
    if (!gles_angle_es1_max_level(p)) GLES_ANGLE_ON_RECT(target, glTexParameteri(t_, p, v));
}
static void gles_angle_TexParameterf(GLenum target, GLenum p, GLfloat v)
{
    if (!gles_angle_es1_max_level(p)) GLES_ANGLE_ON_RECT(target, glTexParameterf(t_, p, v));
}
static void gles_angle_TexParameteriv(GLenum target, GLenum p, const GLint *v)
{
    if (!gles_angle_es1_max_level(p)) GLES_ANGLE_ON_RECT(target, glTexParameteriv(t_, p, v));
}
static void gles_angle_TexParameterfv(GLenum target, GLenum p, const GLfloat *v)
{
    if (!gles_angle_es1_max_level(p)) GLES_ANGLE_ON_RECT(target, glTexParameterfv(t_, p, v));
}
static void gles_angle_GetTexParameteriv(GLenum target, GLenum p, GLint *v)
{
    if (gles_angle_es1_max_level(p)) *v = 1000;
    else GLES_ANGLE_ON_RECT(target, glGetTexParameteriv(t_, p, v));
}
static void gles_angle_GetTexParameterfv(GLenum target, GLenum p, GLfloat *v)
{
    if (gles_angle_es1_max_level(p)) *v = 1000;
    else GLES_ANGLE_ON_RECT(target, glGetTexParameterfv(t_, p, v));
}

/* Each unit's rectangle, where on, at 2D for a draw (see above); the units swapped, as a mask. */
static unsigned gles_angle_rect_draw_begin(GLint old[], GLboolean was_on[], GLfloat matrix[][16])
{
    unsigned swapped = 0;
    GLint active = GL_TEXTURE0, mode = GL_MODELVIEW;
    if (!angle_current || angle_current->es2 || !angle_current->rect_on_mask) return 0;
    for (unsigned u = 0; u < G_N_ELEMENTS(angle_current->rect); u++) {
        GLuint name = angle_current->rect[u];
        if (!angle_current->rect_on[u] || !name) continue;
        unsigned size = GPOINTER_TO_UINT(g_hash_table_lookup(angle_current->rect_size, GUINT_TO_POINTER(name)));
        GLfloat w = MAX(size >> 16, 1), h = MAX(size & 0xffff, 1), m[16];
        if (!swapped) {
            glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
            glGetIntegerv(GL_MATRIX_MODE, &mode);
            glMatrixMode(GL_TEXTURE);
        }
        swapped |= 1u << u;
        glActiveTexture(GL_TEXTURE0 + u);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &old[u]);
        was_on[u] = glIsEnabled(GL_TEXTURE_2D);
        glBindTexture(GL_TEXTURE_2D, name);
        glEnable(GL_TEXTURE_2D);
        glGetFloatv(GL_TEXTURE_MATRIX, matrix[u]);
        for (unsigned c = 0; c < 4; c++) {          /* diag(1/w, 1/h, 1, 1) times the guest's matrix */
            m[c * 4 + 0] = matrix[u][c * 4 + 0] / w;
            m[c * 4 + 1] = matrix[u][c * 4 + 1] / h;
            m[c * 4 + 2] = matrix[u][c * 4 + 2];
            m[c * 4 + 3] = matrix[u][c * 4 + 3];
        }
        glLoadMatrixf(m);
    }
    if (swapped) {
        glActiveTexture(active);
        glMatrixMode(mode);
    }
    return swapped;
}
static void gles_angle_rect_draw_end(unsigned swapped, const GLint old[], const GLboolean was_on[],
                                     GLfloat matrix[][16])
{
    GLint active = GL_TEXTURE0, mode = GL_MODELVIEW;
    if (!swapped) return;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    glGetIntegerv(GL_MATRIX_MODE, &mode);
    glMatrixMode(GL_TEXTURE);
    for (unsigned u = 0; u < G_N_ELEMENTS(angle_current->rect); u++) {
        if (!(swapped & (1u << u))) continue;
        glActiveTexture(GL_TEXTURE0 + u);
        glLoadMatrixf(matrix[u]);
        glBindTexture(GL_TEXTURE_2D, old[u]);
        if (!was_on[u]) glDisable(GL_TEXTURE_2D);
    }
    glActiveTexture(active);
    glMatrixMode(mode);
}
#define GLES_ANGLE_RECT_DRAW(call) do {                                         \
        GLint old_[8];                                                          \
        GLboolean on_[8];                                                       \
        GLfloat m_[8][16];                                                      \
        unsigned swapped_ = gles_angle_rect_draw_begin(old_, on_, m_);          \
        call;                                                                   \
        gles_angle_rect_draw_end(swapped_, old_, on_, m_);                      \
    } while (0)
#include "gles-angle-draw.h"

static void gles_angle_draw_inner(bool elements, GLenum mode, GLint first,
                                  GLsizei count, GLenum itype,
                                  const void *indices)
{
    if (angle_current && gles_angle_is_line_mode(mode) && count > 0) {
        GLfloat max_w = gles_angle_host_max_line_width();
        bool need_wide = angle_current->line_width > max_w;
        bool need_smooth = !angle_current->es2 && angle_current->line_smooth &&
                           (*gles_angle_fn_glIsEnabled)(GL_BLEND);
        if (need_wide || need_smooth) {
            bool done = angle_current->es2
                ? gles_angle_draw_lines_es2(elements, mode, first, count, itype, indices)
                : gles_angle_draw_lines_es1(elements, mode, first, count, itype, indices);
            if (done) return;
        }
    }
    if (elements) {
        GLES_ANGLE_RECT_DRAW((*gles_angle_fn_glDrawElements)(mode, count, itype, indices));
    } else {
        GLES_ANGLE_RECT_DRAW((*gles_angle_fn_glDrawArrays)(mode, first, count));
    }
}

static void gles_angle_draw_dispatch(bool elements, GLenum mode, GLint first,
                                     GLsizei count, GLenum itype,
                                     const void *indices)
{
    if (angle_current && !angle_current->es2 && angle_current->logic_op_on &&
        !gles_angle_has_native_logic_op()) {
        gles_angle_draw_logic_op(elements, mode, first, count, itype, indices);
        return;
    }
    gles_angle_draw_inner(elements, mode, first, count, itype, indices);
}

static void gles_angle_DrawArrays(GLenum mode, GLint first, GLsizei count)
{
    gles_angle_draw_dispatch(false, mode, first, count, 0, NULL);
}
static void gles_angle_DrawElements(GLenum mode, GLsizei count, GLenum type, const void *indices)
{
    gles_angle_draw_dispatch(true, mode, 0, count, type, indices);
}
#undef glActiveTexture
#define glActiveTexture gles_angle_ActiveTexture
#undef glBindTexture
#define glBindTexture gles_angle_BindTexture
#undef glDeleteTextures
#define glDeleteTextures gles_angle_DeleteTextures
#undef glEnable
#define glEnable gles_angle_Enable
#undef glDisable
#define glDisable gles_angle_Disable
#undef glIsEnabled
#define glIsEnabled gles_angle_IsEnabled
#undef glGetIntegerv
#define glGetIntegerv gles_angle_GetIntegerv
#undef glGetFloatv
#define glGetFloatv gles_angle_GetFloatv
#undef glGetBooleanv
#define glGetBooleanv gles_angle_GetBooleanv
#undef glTexImage2D
#define glTexImage2D gles_angle_TexImage2D
#undef glTexSubImage2D
#define glTexSubImage2D gles_angle_TexSubImage2D
#undef glCopyTexImage2D
#define glCopyTexImage2D gles_angle_CopyTexImage2D
#undef glCopyTexSubImage2D
#define glCopyTexSubImage2D gles_angle_CopyTexSubImage2D
#undef glTexParameteri
#define glTexParameteri gles_angle_TexParameteri
#undef glTexParameterf
#define glTexParameterf gles_angle_TexParameterf
#undef glTexParameteriv
#define glTexParameteriv gles_angle_TexParameteriv
#undef glTexParameterfv
#define glTexParameterfv gles_angle_TexParameterfv
#undef glGetTexParameteriv
#define glGetTexParameteriv gles_angle_GetTexParameteriv
#undef glGetTexParameterfv
#define glGetTexParameterfv gles_angle_GetTexParameterfv
/* Small ES 1.1 desktop-name adapters for gles-host-snapshot.c.inc. */
static inline void glLightModeli(GLenum p, GLint v) { glLightModelf(p, (GLfloat)v); }
static inline void glFogi(GLenum p, GLint v) { glFogf(p, (GLfloat)v); }
static inline void glColor4fv(const GLfloat *v) { glColor4f(v[0], v[1], v[2], v[3]); }
static inline void glNormal3fv(const GLfloat *v) { glNormal3f(v[0], v[1], v[2]); }
static inline void glMultiTexCoord4fv(GLenum u, const GLfloat *v) { glMultiTexCoord4f(u, v[0], v[1], v[2], v[3]); }
static inline void gles_angle_TexEnvi(GLenum t, GLenum p, GLint v) { glTexEnviv(t, p, &v); }
#define glTexEnvi gles_angle_TexEnvi

#undef glDrawArrays
#define glDrawArrays gles_angle_DrawArrays
#undef glDrawElements
#define glDrawElements gles_angle_DrawElements
#undef glLineWidth
#define glLineWidth gles_angle_LineWidth
#undef glLogicOp
#define glLogicOp gles_angle_LogicOp
#undef glClientActiveTexture
#define glClientActiveTexture gles_angle_ClientActiveTexture
#undef glEnableClientState
#define glEnableClientState gles_angle_EnableClientState
#undef glDisableClientState
#define glDisableClientState gles_angle_DisableClientState
#undef glVertexPointer
#define glVertexPointer gles_angle_VertexPointer
#undef glColorPointer
#define glColorPointer gles_angle_ColorPointer
#undef glNormalPointer
#define glNormalPointer gles_angle_NormalPointer
#undef glTexCoordPointer
#define glTexCoordPointer gles_angle_TexCoordPointer
#undef glVertexAttribPointer
#define glVertexAttribPointer gles_angle_VertexAttribPointer
#undef glEnableVertexAttribArray
#define glEnableVertexAttribArray gles_angle_EnableVertexAttribArray
#undef glDisableVertexAttribArray
#define glDisableVertexAttribArray gles_angle_DisableVertexAttribArray
#undef glUseProgram
#define glUseProgram gles_angle_UseProgram
#undef glDeleteProgram
#define glDeleteProgram gles_angle_DeleteProgram
#undef glLinkProgram
#define glLinkProgram gles_angle_LinkProgram
