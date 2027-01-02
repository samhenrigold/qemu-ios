/*
 * Persistent ANGLE shader blob cache (EGL_ANDROID_blob_cache) in hw/arm/gles-host-angle.c.inc:
 * store, lookup, atomic overwrite, corrupt-file handling, LRU size-cap eviction, and no-op when unset.
 *
 * SLICE hw/arm/gles-host-angle.c.inc range #define GLES_ANGLE_BLOB_CACHE_ENV | static bool gles_angle_create(
 * CFLAGS -Wall -Wextra -Werror
 * PKG glib-2.0
 */
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <glib.h>
#include <glib/gstdio.h>

typedef void *EGLDisplay;
typedef intptr_t EGLsizeiANDROID;
typedef void (*EGLSetBlobFuncANDROID)(const void *key, EGLsizeiANDROID keySize,
                                      const void *value, EGLsizeiANDROID valueSize);
typedef EGLsizeiANDROID (*EGLGetBlobFuncANDROID)(const void *key, EGLsizeiANDROID keySize,
                                                 void *value, EGLsizeiANDROID valueSize);
typedef void (*PFNEGLSETBLOBCACHEFUNCSANDROIDPROC)(EGLDisplay dpy,
                                                   EGLSetBlobFuncANDROID set,
                                                   EGLGetBlobFuncANDROID get);

static int attach_calls;
static EGLDisplay attached_dpy;
static EGLSetBlobFuncANDROID attached_set;
static EGLGetBlobFuncANDROID attached_get;

static void fake_set_blob_cache_funcs(EGLDisplay dpy, EGLSetBlobFuncANDROID set, EGLGetBlobFuncANDROID get)
{
    attach_calls++;
    attached_dpy = dpy;
    attached_set = set;
    attached_get = get;
}

static void *fake_egl_get_proc_address(const char *name)
{
    if (!strcmp(name, "eglSetBlobCacheFuncsANDROID")) return (void *)fake_set_blob_cache_funcs;
    return NULL;
}

#define eglGetProcAddress fake_egl_get_proc_address

#include "slice.h"

static void set_mtime(const char *path, time_t sec, long nsec)
{
    struct timespec ts[2] = { { sec, nsec }, { sec, nsec } };
    assert(utimensat(AT_FDCWD, path, ts, 0) == 0);
}

static uint64_t dir_blob_stats(const char *dir, int *blob_count, int *tmp_count)
{
    uint64_t total = 0;
    *blob_count = 0;
    *tmp_count = 0;
    GDir *d = g_dir_open(dir, 0, NULL);
    assert(d != NULL);
    const char *name;
    while ((name = g_dir_read_name(d)) != NULL) {
        g_autofree char *path = g_build_filename(dir, name, NULL);
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (g_str_has_prefix(name, ".tmp.")) (*tmp_count)++;
        if (g_str_has_suffix(name, ".blob")) {
            (*blob_count)++;
            total += (uint64_t)st.st_size;
        }
    }
    g_dir_close(d);
    return total;
}

static void remove_tree(const char *dir)
{
    GDir *d = g_dir_open(dir, 0, NULL);
    if (!d) return;
    const char *name;
    while ((name = g_dir_read_name(d)) != NULL) {
        g_autofree char *path = g_build_filename(dir, name, NULL);
        if (g_file_test(path, G_FILE_TEST_IS_DIR)) remove_tree(path);
        else (void)g_unlink(path);
    }
    g_dir_close(d);
    (void)g_rmdir(dir);
}

static void check_unset_is_noop(void)
{
    attach_calls = 0;
    attached_set = NULL;
    attached_get = NULL;
    unsetenv(GLES_ANGLE_BLOB_CACHE_ENV);
    gles_angle_blob_cache_attach((EGLDisplay)0x1234);
    assert(attach_calls == 0);
    assert(attached_set == NULL && attached_get == NULL);

    setenv(GLES_ANGLE_BLOB_CACHE_ENV, "", 1);
    gles_angle_blob_cache_attach((EGLDisplay)0x1234);
    assert(attach_calls == 0);
    unsetenv(GLES_ANGLE_BLOB_CACHE_ENV);
}

static void check_store_lookup_and_overwrite(const char *root)
{
    g_autofree char *cache_dir = g_build_filename(root, "nested", "cache", NULL);
    setenv(GLES_ANGLE_BLOB_CACHE_ENV, cache_dir, 1);
    attach_calls = 0;
    gles_angle_blob_cache_attach((EGLDisplay)0x5678);
    assert(attach_calls == 1);
    assert(attached_dpy == (EGLDisplay)0x5678);
    assert(attached_set == gles_angle_blob_set && attached_get == gles_angle_blob_get);
    assert(g_file_test(cache_dir, G_FILE_TEST_IS_DIR));

    /* Key with path separators, NULs, and high bytes hashes safely inside cache_dir. */
    static const uint8_t key[] = { '.', '.', '/', 's', 'h', 'a', 'd', 'e', 'r', 0, 0xff, 0x42 };
    static const uint8_t val1[] = "compiled-metal-library-v1";
    static const uint8_t val2[] = "compiled-metal-library-v2-longer-payload-0123456789";
    uint8_t buf[128];

    /* Missing key returns 0. */
    assert(attached_get(key, (EGLsizeiANDROID)sizeof(key), NULL, 0) == 0);
    assert(attached_get(key, (EGLsizeiANDROID)sizeof(key), buf, (EGLsizeiANDROID)sizeof(buf)) == 0);

    /* Invalid args are safely ignored. */
    attached_set(NULL, 4, val1, (EGLsizeiANDROID)sizeof(val1));
    attached_set(key, 0, val1, (EGLsizeiANDROID)sizeof(val1));
    attached_set(key, -1, val1, (EGLsizeiANDROID)sizeof(val1));
    attached_set(key, (EGLsizeiANDROID)sizeof(key), NULL, 4);
    attached_set(key, (EGLsizeiANDROID)sizeof(key), val1, 0);
    assert(attached_get(NULL, 4, buf, (EGLsizeiANDROID)sizeof(buf)) == 0);
    assert(attached_get(key, 0, buf, (EGLsizeiANDROID)sizeof(buf)) == 0);
    assert(attached_get(key, (EGLsizeiANDROID)sizeof(key), buf, -1) == 0);

    /* Store, query size, undersized buffer, and full read. */
    attached_set(key, (EGLsizeiANDROID)sizeof(key), val1, (EGLsizeiANDROID)sizeof(val1));
    assert(attached_get(key, (EGLsizeiANDROID)sizeof(key), NULL, 0) == (EGLsizeiANDROID)sizeof(val1));

    memset(buf, 0xAA, sizeof(buf));
    assert(attached_get(key, (EGLsizeiANDROID)sizeof(key), buf, (EGLsizeiANDROID)(sizeof(val1) - 1)) ==
           (EGLsizeiANDROID)sizeof(val1));
    assert(buf[0] == 0xAA); /* undersized buffer must not be modified */

    assert(attached_get(key, (EGLsizeiANDROID)sizeof(key), buf, (EGLsizeiANDROID)sizeof(buf)) ==
           (EGLsizeiANDROID)sizeof(val1));
    assert(memcmp(buf, val1, sizeof(val1)) == 0);

    int blobs = 0, tmps = 0;
    uint64_t bytes1 = dir_blob_stats(cache_dir, &blobs, &tmps);
    assert(blobs == 1 && tmps == 0);
    assert(bytes1 == sizeof(GLESAngleBlobHeader) + sizeof(key) + sizeof(val1));

    /* Atomic overwrite with a different-sized value. */
    attached_set(key, (EGLsizeiANDROID)sizeof(key), val2, (EGLsizeiANDROID)sizeof(val2));
    assert(attached_get(key, (EGLsizeiANDROID)sizeof(key), NULL, 0) == (EGLsizeiANDROID)sizeof(val2));
    memset(buf, 0, sizeof(buf));
    assert(attached_get(key, (EGLsizeiANDROID)sizeof(key), buf, (EGLsizeiANDROID)sizeof(buf)) ==
           (EGLsizeiANDROID)sizeof(val2));
    assert(memcmp(buf, val2, sizeof(val2)) == 0);

    uint64_t bytes2 = dir_blob_stats(cache_dir, &blobs, &tmps);
    assert(blobs == 1 && tmps == 0);
    assert(bytes2 == sizeof(GLESAngleBlobHeader) + sizeof(key) + sizeof(val2));
    assert(angle_blob_total_bytes == bytes2);

    /* Fresh re-attach (simulating a new helper process) reads persisted blob back. */
    assert(gles_angle_blob_cache_configure(NULL, 0) == false);
    assert(gles_angle_blob_get(key, (EGLsizeiANDROID)sizeof(key), NULL, 0) == 0);
    gles_angle_blob_cache_attach((EGLDisplay)0x9999);
    memset(buf, 0, sizeof(buf));
    assert(gles_angle_blob_get(key, (EGLsizeiANDROID)sizeof(key), buf, (EGLsizeiANDROID)sizeof(buf)) ==
           (EGLsizeiANDROID)sizeof(val2));
    assert(memcmp(buf, val2, sizeof(val2)) == 0);

    unsetenv(GLES_ANGLE_BLOB_CACHE_ENV);
}

static void check_corrupt_files(const char *root)
{
    g_autofree char *cache_dir = g_build_filename(root, "corrupt", NULL);
    assert(gles_angle_blob_cache_configure(cache_dir, GLES_ANGLE_BLOB_CACHE_DEFAULT_MAX_BYTES));

    const char *key = "corrupt-key";
    const char *val = "valid-shader-binary-payload";
    size_t klen = strlen(key), vlen = strlen(val);
    uint8_t buf[64];

    g_autofree char *path = gles_angle_blob_path(cache_dir, key, klen, NULL);
    assert(path != NULL);

    /* 1. Empty / truncated file. */
    assert(g_file_set_contents(path, "short", 5, NULL));
    assert(gles_angle_blob_get(key, (EGLsizeiANDROID)klen, buf, (EGLsizeiANDROID)sizeof(buf)) == 0);
    assert(!g_file_test(path, G_FILE_TEST_EXISTS));

    /* 2. Bad magic. */
    gles_angle_blob_set(key, (EGLsizeiANDROID)klen, val, (EGLsizeiANDROID)vlen);
    gchar *raw = NULL;
    gsize raw_len = 0;
    assert(g_file_get_contents(path, &raw, &raw_len, NULL));
    raw[0] ^= 0xFF;
    assert(g_file_set_contents(path, raw, (gssize)raw_len, NULL));
    g_free(raw);
    assert(gles_angle_blob_get(key, (EGLsizeiANDROID)klen, NULL, 0) == 0);
    assert(!g_file_test(path, G_FILE_TEST_EXISTS));

    /* 3. Flipped byte in value payload (checksum mismatch). */
    gles_angle_blob_set(key, (EGLsizeiANDROID)klen, val, (EGLsizeiANDROID)vlen);
    assert(g_file_get_contents(path, &raw, &raw_len, NULL));
    raw[raw_len - 1] ^= 0x01;
    assert(g_file_set_contents(path, raw, (gssize)raw_len, NULL));
    g_free(raw);
    assert(gles_angle_blob_get(key, (EGLsizeiANDROID)klen, buf, (EGLsizeiANDROID)sizeof(buf)) == 0);
    assert(!g_file_test(path, G_FILE_TEST_EXISTS));

    /* 4. Stored key mismatch (same length, recomputed checksum, wrong key bytes). */
    gles_angle_blob_set(key, (EGLsizeiANDROID)klen, val, (EGLsizeiANDROID)vlen);
    assert(g_file_get_contents(path, &raw, &raw_len, NULL));
    raw[sizeof(GLESAngleBlobHeader)] ^= 0x01;
    GLESAngleBlobHeader *hdr = (GLESAngleBlobHeader *)raw;
    hdr->checksum = gles_angle_blob_checksum(raw + sizeof(GLESAngleBlobHeader), klen,
                                             raw + sizeof(GLESAngleBlobHeader) + klen, vlen);
    assert(g_file_set_contents(path, raw, (gssize)raw_len, NULL));
    g_free(raw);
    assert(gles_angle_blob_get(key, (EGLsizeiANDROID)klen, buf, (EGLsizeiANDROID)sizeof(buf)) == 0);
    assert(!g_file_test(path, G_FILE_TEST_EXISTS));

    /* 5. Re-storing after corruption succeeds cleanly. */
    gles_angle_blob_set(key, (EGLsizeiANDROID)klen, val, (EGLsizeiANDROID)vlen);
    memset(buf, 0, sizeof(buf));
    assert(gles_angle_blob_get(key, (EGLsizeiANDROID)klen, buf, (EGLsizeiANDROID)sizeof(buf)) ==
           (EGLsizeiANDROID)vlen);
    assert(memcmp(buf, val, vlen) == 0);
}

static void check_size_cap_lru_eviction(const char *root)
{
    g_autofree char *cache_dir = g_build_filename(root, "evict", NULL);
    const uint64_t cap = 2048;
    assert(gles_angle_blob_cache_configure(cache_dir, cap));

    uint8_t val_a[600], val_b[600], val_c[600], val_d[600], big[2500], out[600];
    memset(val_a, 'A', sizeof(val_a));
    memset(val_b, 'B', sizeof(val_b));
    memset(val_c, 'C', sizeof(val_c));
    memset(val_d, 'D', sizeof(val_d));
    memset(big, 'X', sizeof(big));

    /* Store A, B, C (~628 bytes each => ~1884 bytes <= 2048). */
    gles_angle_blob_set("keyA", 4, val_a, (EGLsizeiANDROID)sizeof(val_a));
    gles_angle_blob_set("keyB", 4, val_b, (EGLsizeiANDROID)sizeof(val_b));
    gles_angle_blob_set("keyC", 4, val_c, (EGLsizeiANDROID)sizeof(val_c));

    /* Give deterministic older timestamps: A oldest, B middle, C newest. */
    g_autofree char *pa = gles_angle_blob_path(cache_dir, "keyA", 4, NULL);
    g_autofree char *pb = gles_angle_blob_path(cache_dir, "keyB", 4, NULL);
    g_autofree char *pc = gles_angle_blob_path(cache_dir, "keyC", 4, NULL);
    set_mtime(pa, 1700000100, 0);
    set_mtime(pb, 1700000200, 0);
    set_mtime(pc, 1700000300, 0);

    /* Read A so its mtime refreshes to "now" (making B the least recently used!). */
    assert(gles_angle_blob_get("keyA", 4, out, (EGLsizeiANDROID)sizeof(out)) == (EGLsizeiANDROID)sizeof(val_a));
    assert(memcmp(out, val_a, sizeof(val_a)) == 0);

    /* Oversized blob (> cap) must be ignored without evicting existing entries. */
    gles_angle_blob_set("keyBig", 6, big, (EGLsizeiANDROID)sizeof(big));
    assert(gles_angle_blob_get("keyBig", 6, NULL, 0) == 0);
    assert(gles_angle_blob_get("keyB", 4, NULL, 0) == (EGLsizeiANDROID)sizeof(val_b));

    /* Store D (~628 bytes): total ~2512 > 2048 -> evict oldest down to <= 75% (1536 bytes).
     * B (t=1700000200) and C (t=1700000300) are oldest; A (refreshed) and D (just written) stay. */
    gles_angle_blob_set("keyD", 4, val_d, (EGLsizeiANDROID)sizeof(val_d));

    int blobs = 0, tmps = 0;
    uint64_t total = dir_blob_stats(cache_dir, &blobs, &tmps);
    assert(tmps == 0);
    assert(total <= cap);
    assert(angle_blob_total_bytes == total);

    /* B must have been evicted; A and D must remain intact. */
    assert(gles_angle_blob_get("keyB", 4, NULL, 0) == 0);
    assert(gles_angle_blob_get("keyA", 4, out, (EGLsizeiANDROID)sizeof(out)) == (EGLsizeiANDROID)sizeof(val_a));
    assert(memcmp(out, val_a, sizeof(val_a)) == 0);
    assert(gles_angle_blob_get("keyD", 4, out, (EGLsizeiANDROID)sizeof(out)) == (EGLsizeiANDROID)sizeof(val_d));
    assert(memcmp(out, val_d, sizeof(val_d)) == 0);
}

int main(void)
{
    g_autofree char *root = g_dir_make_tmp("gles-angle-blob-cache.XXXXXX", NULL);
    assert(root != NULL);

    check_unset_is_noop();
    check_store_lookup_and_overwrite(root);
    check_corrupt_files(root);
    check_size_cap_lru_eviction(root);

    gles_angle_blob_cache_configure(NULL, 0);
    remove_tree(root);
    puts("PASS: ANGLE blob cache handles unset no-op, store/lookup, atomic overwrite, corrupt files, and LRU size cap");
    return 0;
}
