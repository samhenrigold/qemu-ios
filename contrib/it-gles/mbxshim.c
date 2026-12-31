/*
 * mbxshim -- the core both OpenGLES front ends include: contrib/gles-public/opengles.c (2.x on) and gles1x.c (1.x).
 *
 * It forwards GL calls to QEMU, where a real host OpenGL context executes them: the trap and its log, the thunks
 * that need more than a forward, sharegroups and contexts, CoreAnimation's drawables, and IOSurface/CoreSurface
 * bindings. The generated forwarders and the dispatch layout are gles_dispatch.c's.
 */

#include "gles_stubs.h"

/* ------------------------------------------------------------ QEMU_CALL --- */

#define QC_GLES 0x140

#include "../armv6-toolchain/qemu-call.h"

#include "../../include/hw/arm/guest-services/gles-names.h"   /* GLES_ID_MAX (no GLES_FN: the constants only) */
#define GLES_N_HAND (GLES_ID_MAX + 1)      /* hand thunks by wire id: every id, 822 and up too */

#define GLES_OP_PRESENT         0x1000
#define GLES_OP_PRESENT_SURFACE 0x1001
#define GLES_OP_DRAWABLE_STORAGE 0x1008
#define GLES_OP_CAPABILITIES     0x100a
/* its answer's bits, as include/hw/arm/guest-services/gles.h has them (this side builds without that header) */
#define GLES_CAP_FRAMEBUFFER_FETCH 1u
#define GLES_CAP_MAP_BUFFER        2u
#define GLES_CAP_NATIVE_DISPATCH   4u
#define GLES_CAP_FENCE_FINISH      8u

#define CA_FOURCC_BGRA 0x42475241
#define CA_FOURCC_555L 0x4c353535
#define CA_FOURCC_565L 0x4c353635
#define CA_FOURCC_Y420 0x79343230   /* 1.x's movies: Y, Cb and Cr apart */
#define CA_FOURCC_A008 0x41303038   /* 8-bit alpha: CoreAnimation's shadow masks */

extern long write(int, const void *, unsigned long);

static unsigned slen(const char *s) { unsigned n = 0; while (s && s[n]) n++; return n; }
/* The log goes to fd 2 and to the host: fd 2 is unreadable for an app SpringBoard launched, and only the guest
 * side knows whether CoreAnimation took a surface or a frame. */
#define GLES_OP_LOG 0x1002
#define GLES_OP_BIND_SURFACE 0x1003
#define GLES_OP_NEW_SHAREGROUP 0x1004
#define GLES_OP_DELETE_SHAREGROUP 0x1005
#define GLES_OP_NEW_CONTEXT 0x1006
#define GLES_OP_DELETE_CONTEXT 0x1007
#define GLES_OP_SET_ERROR 0x100b    /* gles.h: a refusal of the shim's own, as the context's GL error */

typedef struct MapStorage MapStorage;
typedef struct GuestGC {
    unsigned host, unpack_alignment, api, unpack_row_bytes;
    unsigned *batch, batch_len;   /* opengles.c's command buffer (GLES_BATCH) */
    /* glMapBuffer: the buffers bound here (bindings are per context), and the sharegroup that owns the
     * mapped buffers' memory (buffers are per sharegroup; see s_mapBuffer). */
    unsigned array_buffer, element_buffer;
    struct GuestGC *group;
    MapStorage *maps;             /* on the sharegroup's GuestGC */
    volatile int maps_lock;       /* OSSpinLock */
} GuestGC;
extern void *calloc(unsigned long, unsigned long);
extern void free(void *);
extern void OSSpinLockLock(volatile int *);
extern void OSSpinLockUnlock(volatile int *);
static long long qc(unsigned slot, void *gc, unsigned argc, const unsigned *args);
#define A(...) (const unsigned[]){ __VA_ARGS__ }
static void w(const char *s)
{
    unsigned n = slen(s);

    write(2, s, n);
    qc(GLES_OP_LOG, 0, 2, A((unsigned)(unsigned long)s, n));
}
static void wd(unsigned v)
{
    char b[12], *p = b + 11;
    *p = 0;
    if (!v) *--p = '0';
    while (v) { *--p = '0' + (v % 10); v /= 10; }
    w(p);
}

static void wx(unsigned long v)
{
    char b[11], *p = b + 10;
    *p = 0;
    if (!v) *--p = '0';
    while (v) { *--p = "0123456789abcdef"[v & 15]; v >>= 4; }
    w("0x"); w(p);
}

#ifdef GLES_BATCH
/* opengles.c: queue the call in gc's command buffer and return 1, or flush that
 * buffer and return 0 so the call traps on its own. */
static int gles_batch(unsigned slot, void *gc, unsigned argc, const unsigned *args);
#endif

static long long qc(unsigned slot, void *gc, unsigned argc, const unsigned *args)
{
    volatile qemu_call_t q;
#ifdef GLES_BATCH
    if (gles_batch(slot, gc, argc, args)) return 0;
#endif
    unsigned i;
    unsigned spill[16]; /* separate storage for concurrently issuing GCs */

    for (i = 0; i < QC_GLES_INLINE_ARGS; i++) q.gles.args[i] = 0;

    q.call_number = QC_GLES;
    q.gles.slot = slot;
    q.gles.ctx = gc && ((GuestGC *)gc)->host ? ((GuestGC *)gc)->host : (unsigned)(unsigned long)gc;
    q.gles.argc = argc;
    q.gles.spill = 0;
    q.retval = 0;
    q.error = 0;

    if (argc <= QC_GLES_INLINE_ARGS) {
        for (i = 0; i < argc; i++) q.gles.args[i] = args[i];
    } else {
        for (i = 0; i < argc; i++) spill[i] = args[i];
        q.gles.spill = (unsigned)(unsigned long)spill;
    }

    qemu_call_trap(&q);
    return q.retval;
}

static char *put_dec(char *p, unsigned v)
{
    char b[12], *q = b + 11;
    *q = 0;
    if (!v) *--q = '0';
    while (v) { *--q = '0' + (v % 10); v /= 10; }
    while (*q) *p++ = *q++;
    return p;
}

/*
 * Every refusal this shim makes, named, to the host's counters through the log
 * channel: "[gles-reject] shim:NAME N", which the host counts and the machine's
 * gles-rejects property reads out. Counted here per call and reported at 1, 2,
 * 4, 8... calls, so an entry point an app hammers costs a trap per doubling
 * rather than per call; the host keeps the largest N. A name past the table's
 * 48 is reported once. num, when not ~0u, is appended in decimal.
 */
static void refused(const char *what, const char *name, unsigned num)
{
    static struct { char key[64]; unsigned n; } tab[48];
    char key[64], line[112], *p = key, *e = key + sizeof(key) - 12;
    unsigned i, n = 1;

    while (*what && p < e) *p++ = *what++;
    while (*name && p < e) *p++ = *name++;
    if (num != ~0u) { *p++ = ':'; p = put_dec(p, num); }
    *p = 0;
    for (i = 0; i < 48 && tab[i].key[0]; i++) {
        const char *a = tab[i].key, *b = key;
        while (*a && *a == *b) { a++; b++; }
        if (*a == *b) {
            n = ++tab[i].n;
            if (n & (n - 1)) return;        /* not a power of two: already reported this decade */
            break;
        }
    }
    if (i < 48 && !tab[i].key[0]) {
        for (p = tab[i].key, e = key; (*p++ = *e++);) {}
        tab[i].n = 1;
    }
    p = line;
    for (e = "[gles-reject] shim:"; *e;) *p++ = *e++;
    for (e = key; *e;) *p++ = *e++;
    *p++ = ' ';
    p = put_dec(p, n);
    *p++ = '\n';
    *p = 0;
    w(line);
}

/* The four characters of a surface format, '?' for a byte that is not printable. */
static const char *fourcc_text(unsigned f, char out[5])
{
    unsigned i;
    for (i = 0; i < 4; i++) {
        unsigned c = (f >> (24 - 8 * i)) & 0xff;
        out[i] = c >= 0x20 && c < 0x7f ? c : '?';
    }
    out[4] = 0;
    return out;
}

/* A stub that IS the implementation: a hint the host has nothing to do for. */
static int inert_stub(const char *name)
{
    const char *inert = "glDiscardFramebufferEXT";
    while (*inert && *inert == *name) { inert++; name++; }
    return *inert == *name;
}

/* Touch upload pages before the call. The host faults an untouched page in
 * itself (gles_guest_rw raises the abort and the call is reissued), but that
 * is a trap round trip per page; a normal ARM load here is cheaper. */
static int guest_fault_read(unsigned long base, unsigned bytes)
{
    if (!base || !bytes || bytes > 64u * 1024 * 1024 || base > ~0UL - bytes) return 0;
    volatile const unsigned char *p = (void *)base;
    for (unsigned x = 0; x < bytes; x += 4096) (void)p[x];
    (void)p[bytes - 1];
    return 1;
}

/* Readback destinations need ordinary guest stores before the trap as well.
 * Let the native VM resolve write/COW faults at an actual store instruction;
 * preserve the existing bytes, and never bypass the mapping's permissions. */
static int guest_fault_write(unsigned long base, unsigned bytes)
{
    if (!base || !bytes || bytes > 64u * 1024 * 1024 || base > ~0UL - bytes) return 0;
    volatile unsigned char *p = (void *)base;
    for (unsigned x = 0; x < bytes; x += 4096) p[x] = p[x];
    p[bytes - 1] = p[bytes - 1];
    return 1;
}

/* Bytes per texel of the format/type pairs the host takes (gles_texel_bytes there),
 * so the upload's pages can be touched before the trap; 0 leaves that to the host. */
static unsigned texture_bytes(void *gc, unsigned width, unsigned height,
                              unsigned format, unsigned type)
{
    unsigned bpp = 0, comps = 0;
    switch (format) {
    case 0x1908: case 0x80e1: comps = 4; break;             /* RGBA, BGRA */
    case 0x1907: comps = 3; break;                          /* RGB */
    case 0x190a: comps = 2; break;                          /* LUMINANCE_ALPHA */
    case 0x1906: case 0x1909: case 0x1902: comps = 1; break; /* ALPHA, LUMINANCE, DEPTH_COMPONENT */
    }
    switch (type) {
    case 0x8363: bpp = format == 0x1907 ? 2 : 0; break;     /* RGB 5_6_5 */
    case 0x8033: case 0x8034: bpp = format == 0x1908 ? 2 : 0; break;    /* RGBA 4_4_4_4, 5_5_5_1 */
    case 0x8365: case 0x8366: bpp = format == 0x80e1 ? 2 : 0; break;    /* BGRA 4_4_4_4_REV, 1_5_5_5_REV */
    case 0x8035: case 0x8367: bpp = comps == 4 ? 4 : 0; break;          /* 8_8_8_8, 8_8_8_8_REV */
    case 0x1401: bpp = format == 0x1902 ? 0 : comps; break;             /* UNSIGNED_BYTE */
    case 0x1403: bpp = format == 0x1902 ? 2 : 0; break;                 /* depth as UNSIGNED_SHORT */
    case 0x1405: bpp = format == 0x1902 ? 4 : 0; break;                 /* depth as UNSIGNED_INT */
    case 0x1406: bpp = 4 * comps; break;                                /* FLOAT */
    case 0x8d61: bpp = 2 * comps; break;                                /* HALF_FLOAT_OES */
    }
    if (!bpp || !width || !height || width > (64u << 20)) return 0;
    unsigned alignment = gc ? ((GuestGC *)gc)->unpack_alignment : 0;
    if (!alignment) alignment = 4;
    unsigned row = width * bpp, stride = (row + alignment - 1) & ~(alignment - 1);
    unsigned row_bytes = gc ? ((GuestGC *)gc)->unpack_row_bytes : 0;
    if (row_bytes >= row) stride = row_bytes;   /* GL_UNPACK_ROW_BYTES_APPLE */
    unsigned long long total = (unsigned long long)(height - 1) * stride + row;
    return total <= (64u << 20) ? (unsigned)total : 0;
}

/* ------------------------------------------------------- implemented slots --
 *
 * The calls that need more than gles_dispatch.c's forwarder. Arguments are `unsigned` even where GL says `float`:
 * armv6 soft-float AAPCS passes floats in core registers as bit patterns, which is what the host takes.
 */

/*
 * Answered here because the app reads the bytes, which must be guest memory. Never 0: an app passes the answer
 * straight to strstr (both Temple Run builds). Only the 1.x front end reaches this one, and answers GL_EXTENSIONS
 * itself; opengles.c has its own.
 */
static const char *s_getString(void *gc, unsigned name)
{
    (void)gc;
    switch (name) {
    case 0x1F00: return "Imagination Technologies";   /* GL_VENDOR   */
    case 0x1F01: return "PowerVR MBX";                /* GL_RENDERER */
    case 0x1F02: return "OpenGL ES-CM 1.1";           /* GL_VERSION  */
    default:     return "";
    }
}
static int s_texImage2D(void *gc, unsigned target, unsigned level, unsigned ifmt,
                        unsigned wd_, unsigned ht, unsigned border,
                        unsigned fmt, unsigned type, unsigned pixels)
    { guest_fault_read(pixels, texture_bytes(gc, wd_, ht, fmt, type));
      return (int)qc(301, gc, 9,
                     A(target, level, ifmt, wd_, ht, border, fmt, type, pixels)); }
static int s_loadMatrixx(void *gc, unsigned a0)
    { if (!guest_fault_read(a0, 64)) return -1; return (int)qc(786, gc, 1, A(a0)); }
static int s_multMatrixx(void *gc, unsigned a0)
    { if (!guest_fault_read(a0, 64)) return -1; return (int)qc(789, gc, 1, A(a0)); }

static int s_texSubImage2D(void *gc, unsigned target, unsigned level,
                           unsigned xoff, unsigned yoff, unsigned wd_,
                           unsigned ht, unsigned fmt, unsigned type,
                           unsigned pixels)
    { guest_fault_read(pixels, texture_bytes(gc, wd_, ht, fmt, type));
      return (int)qc(307, gc, 9,
                     A(target, level, xoff, yoff, wd_, ht, fmt, type, pixels)); }
static int s_bindBuffer(void *gc, unsigned target, unsigned buf)
    {
        if (gc && target == 0x8892) ((GuestGC *)gc)->array_buffer = buf;          /* ARRAY_BUFFER */
        if (gc && target == 0x8893) ((GuestGC *)gc)->element_buffer = buf;        /* ELEMENT_ARRAY_BUFFER */
        return (int)qc(642, gc, 2, A(target, buf));
    }

static int s_pixelStorei(void *gc, unsigned pname, unsigned param)
    {
        if (gc && pname == 0x0cf5 && (param == 1 || param == 2 || param == 4 || param == 8))
            ((GuestGC *)gc)->unpack_alignment = param;
        if (gc && pname == 0x8a16)                  /* GL_UNPACK_ROW_BYTES_APPLE */
            ((GuestGC *)gc)->unpack_row_bytes = param;
        return (int)qc(195, gc, 2, A(pname, param));
    }

static int s_compressedTexImage2D(void *gc, unsigned target, unsigned level,
                                  unsigned ifmt, unsigned wd_, unsigned ht,
                                  unsigned border, unsigned imgsz,
                                  unsigned data)
    { guest_fault_read(data, imgsz);
      return (int)qc(380, gc, 8,
                     A(target, level, ifmt, wd_, ht, border, imgsz, data)); }
/*
 * glMapBuffer (OES_mapbuffer). A buffer's bytes live in the host, which cannot allocate guest memory, so this
 * shim gives the mapping memory of its own: one block per mapped buffer, owned by the sharegroup (where buffer
 * names live), kept for the buffer's next map and freed with the buffer. The host copies the buffer into it at
 * glMapBuffer and back at glUnmapBuffer. The app's own glBufferData pointer is never used: an app may free that
 * once the call returns.
 */
struct MapStorage { unsigned name, size; void *data; MapStorage *next; };
static GuestGC *map_owner(void *gc)
{
    GuestGC *c = gc;
    return c && c->group ? c->group : c;
}
static void map_free(GuestGC *owner, unsigned n, const unsigned *names)
{
    OSSpinLockLock(&owner->maps_lock);
    for (MapStorage **link = &owner->maps; *link;) {
        MapStorage *m = *link;
        unsigned i = 0;
        while (names && i < n && names[i] != m->name) i++;
        if (!names || i < n) { *link = m->next; free(m->data); free(m); }
        else link = &m->next;
    }
    OSSpinLockUnlock(&owner->maps_lock);
}
static int s_deleteBuffers(void *gc, unsigned n, unsigned ids)
    {
        if (gc && n && n < 0x10000 && guest_fault_read(ids, n * 4))
            map_free(map_owner(gc), n, (const unsigned *)(unsigned long)ids);
        return (int)qc(643, gc, 2, A(n, ids));
    }
static void *s_mapBuffer(void *gc, unsigned target, unsigned access)
    {
        GuestGC *c = gc, *owner = map_owner(gc);
        unsigned name = !c ? 0 : target == 0x8893 ? c->element_buffer : target == 0x8892 ? c->array_buffer : 0;
        volatile int size = 0;
        void *data = 0;

        /* No buffer bound, or an empty one: the host sets the error. */
        if (name && qc(651, gc, 3, A(target, 0x8764, (unsigned)(unsigned long)&size)) >= 0 &&  /* BUFFER_SIZE */
            size > 0 && size <= 64 * 1024 * 1024) {
            OSSpinLockLock(&owner->maps_lock);
            MapStorage *m = owner->maps;
            while (m && m->name != name) m = m->next;
            if (!m && (m = calloc(1, sizeof(*m)))) { m->name = name; m->next = owner->maps; owner->maps = m; }
            if (m && m->size < (unsigned)size) { free(m->data); m->data = calloc(1, size); m->size = m->data ? size : 0; }
            data = m ? m->data : 0;
            OSSpinLockUnlock(&owner->maps_lock);
            /* The host writes the buffer into it: touch the pages for writing first, as guest_fault_read does
             * for reads, rather than have the host take a fault per page. */
            if (data) for (int x = 0; x < size; x += 4096) ((volatile unsigned char *)data)[x] = 0;
        }
        long long mapped = qc(649, gc, 3, A(target, access, (unsigned)(unsigned long)data));
        return mapped > 0 ? (void *)(unsigned long)mapped : 0;
    }
/* Range maps use the same sharegroup-owned storage as OES_mapbuffer, but
 * return the start of the requested range, not the buffer's base. */
static void *s_mapBufferRange(void *gc, unsigned target, unsigned offset,
                              unsigned length, unsigned access)
{
    GuestGC *c = gc, *owner = map_owner(gc);
    unsigned name = !c ? 0 : target == 0x8893 ? c->element_buffer :
                    target == 0x8892 ? c->array_buffer : 0;
    volatile int size = 0, mapped_before = 0;
    void *data = 0;
    if (name && length && length <= 64 * 1024 * 1024 &&
        qc(651, gc, 3, A(target, 0x88bc, (unsigned)(unsigned long)&mapped_before)) >= 0 &&
        !mapped_before &&
        qc(651, gc, 3, A(target, 0x8764, (unsigned)(unsigned long)&size)) >= 0 &&
        size > 0 && offset <= (unsigned)size && length <= (unsigned)size - offset) {
        OSSpinLockLock(&owner->maps_lock);
        MapStorage *m = owner->maps;
        while (m && m->name != name) m = m->next;
        if (!m && (m = calloc(1, sizeof(*m)))) {
            m->name = name; m->next = owner->maps; owner->maps = m;
        }
        if (m && m->size < length) {
            free(m->data); m->data = calloc(1, length);
            m->size = m->data ? length : 0;
        }
        data = m ? m->data : 0;
        OSSpinLockUnlock(&owner->maps_lock);
        if (data) for (unsigned x = 0; x < length; x += 4096)
            ((volatile unsigned char *)data)[x] = 0;
    }
    long long mapped = qc(858, gc, 5,
        A(target, offset, length, access, (unsigned)(unsigned long)data));
    return mapped > 0 ? (void *)(unsigned long)mapped : 0;
}
static int s_bufferData(void *gc, unsigned target, unsigned size,
                        unsigned data, unsigned usage)
    { guest_fault_read(data, size);
      return (int)qc(646, gc, 4, A(target, size, data, usage)); }
static int s_texStorage2D(void *gc, unsigned target, unsigned levels,
                          unsigned format, unsigned width, unsigned height)
    { return (int)qc(919, gc, 5, A(target, levels, format, width, height)); }
static int s_bufferSubData(void *gc, unsigned target, unsigned offset,
                           unsigned size, unsigned data)
    { guest_fault_read(data, size);
      return (int)qc(647, gc, 4, A(target, offset, size, data)); }

/* ------------------------------------------------------- sharegroups and contexts --- */

static int GLESCreateSharegroup(void **out)
{
    if (!out) return 0;
    *out = 0;
    GuestGC *group = calloc(1, sizeof(*group));
    if (!group) return 0;
    long long host = qc(GLES_OP_NEW_SHAREGROUP, 0, 0, A(0));
    if (host < 0) { free(group); return 0; }
    group->host = (unsigned)host;
    *out = group;
    return 1;
}

static int GLESDestroySharegroup(void *sg)
{
    if (sg && ((GuestGC *)sg)->host) qc(GLES_OP_DELETE_SHAREGROUP, 0, 1, A(((GuestGC *)sg)->host));
    if (sg) map_free(sg, 0, 0);
    free(sg);
    return 0;
}

/* The thunks above, by wire id; 0 = none, and the row's generated forwarder is used. */
static void gles_hand_table(void **table)
{
    unsigned i;

    for (i = 0; i < GLES_N_HAND; i++) table[i] = 0;
    table[117] = (void *)s_getString;
    table[195] = (void *)s_pixelStorei;
    table[301] = (void *)s_texImage2D;
    table[307] = (void *)s_texSubImage2D;
    table[380] = (void *)s_compressedTexImage2D;
    table[642] = (void *)s_bindBuffer;
    table[643] = (void *)s_deleteBuffers;
    table[646] = (void *)s_bufferData;
    table[647] = (void *)s_bufferSubData;
    table[649] = (void *)s_mapBuffer;
    table[786] = (void *)s_loadMatrixx;
    table[789] = (void *)s_multMatrixx;
    table[858] = (void *)s_mapBufferRange;
    table[919] = (void *)s_texStorage2D;
}

static int GLESCreateGCWithAPI(void *sharegroup, void **gc_out, unsigned api)
{
    if (api > 2) return 0;
    if (!gc_out || !sharegroup) return 0;
    GuestGC *gc = calloc(1, sizeof(*gc));
    if (!gc) return 0;
    if (((GuestGC *)sharegroup)->host) {
        long long host = api ? qc(GLES_OP_NEW_CONTEXT, 0, 2, A(((GuestGC *)sharegroup)->host, api)) : -1;
        /* Older hosts accept only the one-word constructor. */
        if (host == -1) host = qc(GLES_OP_NEW_CONTEXT, 0, 1, A(((GuestGC *)sharegroup)->host));
        if (host <= 0) { free(gc); return 0; }
        gc->host = (unsigned)host;
    }
    gc->api = api;
    gc->group = sharegroup;
    w("[mbxshim] GLESCreateGC\n");
    *gc_out = gc;
    return 1;
}

/*
 * The layer a GC draws to and the surface CoreAnimation gave it for this frame. One per GC: an app has a view per
 * CAEAGLLayer (Cube Runner two), and CA identifies a view by its block, which it hands back as createBuffer's arg0.
 */
typedef struct {
    void *gc;                 /* identity; 0 means the slot is free */
    void *drawable;
    void *block[8];           /* CA indexes this -- must be per view */
    void *ref;
    unsigned base, stride, width, height, format;
    unsigned char need_buffer;
} ca_view_t;

#define CA_MAX_VIEWS 4
static ca_view_t ca_views[CA_MAX_VIEWS];

/* Look a view up by the GC that owns it, optionally allocating a slot. */
static ca_view_t *ca_view_for_gc(void *gc, int create)
{
    int i, free_slot = -1;

    for (i = 0; i < CA_MAX_VIEWS; i++) {
        if (ca_views[i].gc == gc) return &ca_views[i];
        if (!ca_views[i].gc && free_slot < 0) free_slot = i;
    }
    if (!create || free_slot < 0) return 0;
    ca_views[free_slot].gc = gc;
    return &ca_views[free_slot];
}

static ca_view_t *ca_view_for_block(void *blk)
{
    int i;

    for (i = 0; i < CA_MAX_VIEWS; i++) {
        if (ca_views[i].gc && (void *)ca_views[i].block == blk) {
            return &ca_views[i];
        }
    }
    return 0;
}

static void ca_detach_view(ca_view_t *v);

static int GLESDestroyGC(void *gc)
{
    ca_detach_view(ca_view_for_gc(gc, 0));
    if (gc && ((GuestGC *)gc)->host) qc(GLES_OP_DELETE_CONTEXT, gc, 0, A(0));
    if (gc && !((GuestGC *)gc)->group) map_free(gc, 0, 0);
    free(gc);
    return 0;
}

static int surface_is_core;
static const void *(*p_surface_retain)(const void *);
static void (*p_surface_release)(const void *);
static void *iosurf;    /* IOSurface.framework handle */
static void *(*p_IOSurfaceGetBaseAddress)(void *);
static unsigned (*p_IOSurfaceGetBytesPerRow)(void *);
static unsigned (*p_IOSurfaceGetWidth)(void *);
static unsigned (*p_IOSurfaceGetHeight)(void *);
static unsigned (*p_IOSurfaceGetPixelFormat)(void *);
static unsigned (*p_IOSurfaceGetBytesPerElement)(void *);
static unsigned (*p_IOSurfaceGetPlaneCount)(void *);
static void *(*p_IOSurfaceGetBaseAddressOfPlane)(void *, unsigned);
static unsigned (*p_IOSurfaceGetBytesPerRowOfPlane)(void *, unsigned);
static unsigned (*p_IOSurfaceGetWidthOfPlane)(void *, unsigned);
static unsigned (*p_IOSurfaceGetHeightOfPlane)(void *, unsigned);
static int (*p_IOSurfaceLock)(void *, unsigned, unsigned *);
static int (*p_IOSurfaceUnlock)(void *, unsigned, unsigned *);
static unsigned (*p_IOSurfaceGetID)(void *);

/* 3.x+ surfaces are IOSurfaces; 1.x and 2.x have CoreSurface.framework, whose CoreSurfaceBuffer* calls are the same
 * set (but GetPixelFormatType, and a Lock with no seed). The read lock differs. IOSurface takes 1
 * (kIOSurfaceLockReadOnly). 2.x's CoreSurface maps a PurpleGfxMem display buffer only for a lock with 2, what
 * QuartzCore's CADisplayCoreSurface::lock passes; with 1 its base stays 0. 1.x takes 3, as its own GL driver does:
 * 1 leaves a LayerKit image unmapped, and 2 panics 3A101a's IOCoreSurface. The mapping outlives the unlock, as the
 * host's later write-back needs. */
static unsigned surface_lock_flags = 1;
static void *surface_sym(const char *prefix, const char *name)
{
    char full[64];
    unsigned i = 0, k = 0;
    while (prefix[k] && i < sizeof full - 1) full[i++] = prefix[k++];
    for (k = 0; name[k] && i < sizeof full - 1;) full[i++] = name[k++];
    full[i] = 0;
    return dlsym(iosurf, full);
}

static void iosurface_init(void)
{
    const char *pre = "IOSurface";
    if (iosurf) return;
    iosurf = dlopen("/System/Library/PrivateFrameworks/IOSurface.framework/IOSurface",
                    RTLD_NOW);
    if (!iosurf) {
        /* 1.x ships CoreSurface as a public framework (3A101a: Frameworks/CoreSurface.framework), 2.x as
         * a private one. The public path goes first: dyld's framework fallback path (which has
         * /System/Library/Frameworks, not PrivateFrameworks) would hand 1.x's for the private one. */
        pre = "CoreSurfaceBuffer";
        surface_lock_flags = 3;
        iosurf = dlopen("/System/Library/Frameworks/CoreSurface.framework/CoreSurface", RTLD_NOW);
    }
    if (!iosurf) {
        surface_lock_flags = 2;
        iosurf = dlopen("/System/Library/PrivateFrameworks/CoreSurface.framework/CoreSurface", RTLD_NOW);
    }
    if (!iosurf) { w("[mbxshim] neither IOSurface nor CoreSurface is available\n"); return; }
    surface_is_core = pre[0] != 'I';
    p_IOSurfaceGetBaseAddress = surface_sym(pre, "GetBaseAddress");
    p_IOSurfaceGetBytesPerRow = surface_sym(pre, "GetBytesPerRow");
    p_IOSurfaceGetWidth       = surface_sym(pre, "GetWidth");
    p_IOSurfaceGetHeight      = surface_sym(pre, "GetHeight");
    p_IOSurfaceGetPixelFormat = surface_sym(pre, pre[0] == 'I' ? "GetPixelFormat" : "GetPixelFormatType");
    p_IOSurfaceGetBytesPerElement = surface_sym(pre, "GetBytesPerElement");
    p_IOSurfaceGetPlaneCount = surface_sym(pre, "GetPlaneCount");
    p_IOSurfaceGetBaseAddressOfPlane = surface_sym(pre, "GetBaseAddressOfPlane");
    p_IOSurfaceGetBytesPerRowOfPlane = surface_sym(pre, "GetBytesPerRowOfPlane");
    p_IOSurfaceGetWidthOfPlane = surface_sym(pre, "GetWidthOfPlane");
    p_IOSurfaceGetHeightOfPlane = surface_sym(pre, "GetHeightOfPlane");
    p_IOSurfaceLock           = surface_sym(pre, "Lock");
    p_IOSurfaceUnlock         = surface_sym(pre, "Unlock");
    p_IOSurfaceGetID          = surface_sym(pre, "GetID");
    {
        void *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/"
                          "CoreFoundation", RTLD_NOW);
        if (cf) {
            p_surface_retain = dlsym(cf, "CFRetain");
            p_surface_release = dlsym(cf, "CFRelease");
        }
    }
}

static void surface_log(unsigned base, unsigned stride, unsigned width, unsigned height,
                        unsigned format)
{
    w("[mbxshim]   candidate surface base="); wd(base);
    w(" stride="); wd(stride);
    w(" "); wd(width); w("x"); wd(height);
    w(" fmt="); wd(format); w("\n");
}

/* Whether an accepted surface with this geometry was already reported; records it if not. CA rotates two or three
 * buffers, and a log line per frame is a trap and a syslog message each (a quarter of Flight Control's CPU time). */
static int surface_seen(unsigned base, unsigned stride, unsigned width, unsigned height,
                        unsigned format)
{
    static unsigned seen[8][4], next;
    unsigned shape = width << 16 ^ height, i;

    for (i = 0; i < 8; i++) {
        if (seen[i][0] == base && seen[i][1] == stride && seen[i][2] == shape &&
            seen[i][3] == format) {
            return 1;
        }
    }
    seen[next][0] = base;
    seen[next][1] = stride;
    seen[next][2] = shape;
    seen[next][3] = format;
    next = (next + 1) % 8;
    return 0;
}

/* Reads a surface's geometry, and rejects numbers that do not agree: the getters answer garbage for an object that
 * is no surface, and the host would write the frame to that address. */
static int surface_capture(ca_view_t *v, void *s)
{
    unsigned base, stride, width, height, format, bpp;

    iosurface_init();
    if (!v || !s || !p_IOSurfaceGetBaseAddress) return 0;

    base   = (unsigned)(unsigned long)p_IOSurfaceGetBaseAddress(s);
    stride = p_IOSurfaceGetBytesPerRow ? p_IOSurfaceGetBytesPerRow(s) : 0;
    width  = p_IOSurfaceGetWidth  ? p_IOSurfaceGetWidth(s)  : 0;
    height = p_IOSurfaceGetHeight ? p_IOSurfaceGetHeight(s) : 0;
    format = p_IOSurfaceGetPixelFormat ? p_IOSurfaceGetPixelFormat(s) : 0;

    /* A 565 surface's stride is measured at 2 bytes a pixel. */
    bpp = (format == CA_FOURCC_565L || format == CA_FOURCC_555L) ? 2 : 4;
    if (!base || width == 0 || height == 0 ||
        width > 2048 || height > 2048 || stride < width * bpp ||
        stride > width * bpp + 4096) {
        char fourcc[5];
        surface_log(base, stride, width, height, format);
        w("[mbxshim]   -> REJECTED (not a plausible IOSurface); "
          "keeping panel fallback\n");
        refused("drawable:", fourcc_text(format, fourcc), ~0u);
        return 0;
    }

    v->ref    = s;
    v->base   = base;
    v->stride = stride;
    v->width  = width;
    v->height = height;
    v->format = format;
    if (!surface_seen(base, stride, width, height, format)) {
        surface_log(base, stride, width, height, format);
        w("[mbxshim]   -> accepted\n");
    }
    return 1;
}

/* ------------------------------------------ the CoreAnimation drawable ----
 *
 * The drawable is a table of callbacks, not a buffer (7E18's MBXGLEngine, armv6):
 *
 *   +0x04 bind(drawable, fourcc, block)   0xd81c. block is {context, create, destroy, 0, 0, GC}; CA calls
 *                                         create(block, surface) for each of the layer's surfaces.
 *   +0x08 unbind(drawable)                0x1bee4, before a rebind and on teardown.
 *   +0x0c nextBuffer(drawable)            0xd618, once per frame: the surface to render this frame into. CA
 *                                         rotates them, so an address kept from the last frame is on screen.
 *   +0x10 present(drawable, 1)            0xd70c, once the frame is in that surface.
 *
 * bind, nextBuffer, present and create all report failure as 0.
 */

typedef int (*ca_bind_fn)(void *drawable, unsigned fourcc, void **block);
typedef int (*ca_unbind_fn)(void *drawable);
typedef void *(*ca_next_fn)(void *drawable);
typedef int (*ca_present_fn)(void *drawable, unsigned n);

static unsigned char present_logged;
static unsigned present_ok, present_fail;
static unsigned char surface_logged;

/* Stock 5F138 createBuffer locks CoreSurface with flags 3 before getters,
 * retaining that mapping until destroyBuffer. Track every rotating buffer,
 * separately per callback block; IOSurface behavior remains unchanged. */
typedef struct ca_surface_lock {
    ca_view_t *view;
    void *surface;
    struct ca_surface_lock *next;
} ca_surface_lock;
static ca_surface_lock *ca_surface_locks;

static int ca_surface_acquire(ca_view_t *v, void *surface)
{
    ca_surface_lock *item;
    iosurface_init();
    if (!v || !surface) return 0;
    if (!surface_is_core) return 1;
    for (item = ca_surface_locks; item; item = item->next) {
        if (item->view == v && item->surface == surface) return 1;
    }
    if (!p_IOSurfaceLock || !p_IOSurfaceUnlock ||
        !p_surface_retain || !p_surface_release) {
        refused("ca:", "lock-api", ~0u);
        return 0;
    }
    item = calloc(1, sizeof *item);
    if (!item) {
        refused("ca:", "lock-allocation", ~0u);
        return 0;
    }
    if (p_IOSurfaceLock(surface, 3, 0)) {
        free(item);
        refused("ca:", "lock", ~0u);
        return 0;
    }
    p_surface_retain(surface);
    item->view = v;
    item->surface = surface;
    item->next = ca_surface_locks;
    ca_surface_locks = item;
    return 1;
}

static void ca_surface_release(ca_view_t *v, void *surface)
{
    ca_surface_lock **link = &ca_surface_locks;
    while (*link) {
        ca_surface_lock *item = *link;
        if (item->view == v && (!surface || item->surface == surface)) {
            /* Unlink before callbacks; teardown may already have destroyed it. */
            *link = item->next;
            if (p_IOSurfaceUnlock(item->surface, 3, 0)) {
                refused("ca:", "unlock", ~0u);
            }
            p_surface_release(item->surface);
            free(item);
            if (surface) return;
        } else {
            link = &item->next;
        }
    }
}

static int ca_create_buffer(void *ctx, void *surface)
{
    /* ctx is the block we handed CA at bind time, which names the view. */
    ca_view_t *v = ca_view_for_block(ctx);

    w("[mbxshim] CA createBuffer surface="); wx((unsigned long)surface); w("\n");
    if (!ca_surface_acquire(v, surface)) return 0;
    if (surface_capture(v, surface)) return 1;
    ca_surface_release(v, surface);
    return 0;
}

/* This frame's surface from CA, at most once per frame (need_buffer). */
static int ca_next_buffer(ca_view_t *v)
{
    void **vt;
    void *s;

    if (!v || !v->drawable) return 0;
    vt = v->drawable;
    if (!v->need_buffer) return v->ref != 0;

    s = ((ca_next_fn)vt[3])(v->drawable);
    if (!s) {
        w("[mbxshim] drawable->nextBuffer returned nothing\n");
        refused("ca:", "nextbuffer", ~0u);
        return 0;
    }
    v->need_buffer = 0;
    if (s == v->ref) {
        return v->base != 0;
    }
    if (!surface_logged) {
        surface_logged = 1;
        w("[mbxshim] drawable->nextBuffer -> "); wx((unsigned long)s); w("\n");
    }
    return surface_capture(v, s);
}

static int ca_destroy_buffer(void *ctx, void *surface)
{
    ca_view_t *v = ca_view_for_block(ctx);

    w("[mbxshim] CA destroyBuffer surface="); wx((unsigned long)surface); w("\n");
    if (v) ca_surface_release(v, surface);
    if (v && v->ref == surface) {
        /* Whatever replaces it will arrive through createBuffer. Presenting into
         * a destroyed surface writes into freed memory. */
        v->ref = 0;
        v->base = 0;
    }
    return 1;
}

/* Match 7E18 _DetachTexture: return an acquired buffer before unbinding.
 * CA refuses a second bind while the layer still belongs to the first one.
 * Keep the callback block registered until unbind finishes: CA can synchronously
 * destroy its surfaces through that block during teardown. */
static void ca_detach_view(ca_view_t *v)
{
    ca_view_t empty = {0};
    if (!v) return;
    if (v->drawable) {
        void **vt = v->drawable;
        if (!v->need_buffer && v->ref && vt[4]) {
            ((ca_present_fn)vt[4])(v->drawable, 1);
        }
        if (vt[2]) ((ca_unbind_fn)vt[2])(v->drawable);
    }
    ca_surface_release(v, 0);
    *v = empty;
}

/* A mapped IOSurface can still contain demand-paged memory. Touch it first,
 * as for uploads: cheaper than the host faulting it in page by page. */
static int surface_fault_read(unsigned long base, unsigned stride, unsigned rows,
                               unsigned bytes)
{
    unsigned row;
    /* Up to the host's 4096x4096 32-bit surface, so an oversize one reaches its counter and paint. */
    if (!base || !rows || rows > 4096 || !bytes || stride < bytes || stride > 16384 ||
        base > ~0UL - ((unsigned long)(rows - 1) * stride + bytes))
        return 0;
    for (row = 0; row < rows; row++) {
        guest_fault_read(base + row * stride, bytes);
    }
    return 1;
}

/* 7E18's engine at 0xd918 takes (gc, GL target, IOSurface), not
 * (gc, IOSurface, ...). The target is 0x84f5 or 0x8d41; treating it as a
 * surface pointer crashes the compositor. Texture bindings never own a view. */
static int GLESBindCoreSurfaceAs(void *gc, unsigned target, void *surface,
                                unsigned gl_format, int plane,
                                unsigned view_width, unsigned view_height);
static int GLESBindCoreSurface(void *gc, unsigned target, void *surface)
{
    return GLESBindCoreSurfaceAs(gc, target, surface, 0, -1, 0, 0);
}

/* gl_format: the layout the caller's GL arguments give the surface, used when the IOSurface carries no pixel format; 0 = none. plane: the plane of a
 * two-plane surface the caller asked for, or -1 for the whole surface. */
static int GLESBindCoreSurfaceAs(void *gc, unsigned target, void *surface,
                                unsigned gl_format, int plane,
                                unsigned view_width, unsigned view_height)
{
    unsigned base, stride, width, height, format, uv = 0, uvstride = 0, cr = 0;
    unsigned view_element = 0;
    int result;
    if (!surface) {
        return qc(GLES_OP_BIND_SURFACE, gc, 8, A(target,0,0,0,0,0,0,0)) == 0;
    }
    iosurface_init();
    if (!p_IOSurfaceLock || !p_IOSurfaceUnlock ||
        !p_IOSurfaceGetBaseAddress || !p_IOSurfaceGetBytesPerRow ||
        !p_IOSurfaceGetWidth || !p_IOSurfaceGetHeight || !p_IOSurfaceGetPixelFormat) {
        return 0;
    }
    if (p_IOSurfaceLock(surface, surface_lock_flags, 0)) return 0;
    base = (unsigned)p_IOSurfaceGetBaseAddress(surface);
    stride = p_IOSurfaceGetBytesPerRow(surface);
    width = p_IOSurfaceGetWidth(surface);
    height = p_IOSurfaceGetHeight(surface);
    format = p_IOSurfaceGetPixelFormat(surface);
    if (!format) format = gl_format;
    if (p_IOSurfaceGetPlaneCount && p_IOSurfaceGetPlaneCount(surface) == 2 &&
        p_IOSurfaceGetBaseAddressOfPlane && p_IOSurfaceGetBytesPerRowOfPlane) {
        base = (unsigned)p_IOSurfaceGetBaseAddressOfPlane(surface, 0);
        stride = p_IOSurfaceGetBytesPerRowOfPlane(surface, 0);
        uv = (unsigned)p_IOSurfaceGetBaseAddressOfPlane(surface, 1);
        uvstride = p_IOSurfaceGetBytesPerRowOfPlane(surface, 1);
        /* One plane as its own texture, as 5.x on CoreAnimation draws a 4:2:0 surface (Cover Flow's covers from
         * the JPEG block): its luma as GL_LUMINANCE, its Cb/Cr as GL_LUMINANCE_ALPHA, converted by its own
         * shader. Converting the whole surface for each of the two made it convert RGB as YCbCr. */
        if ((plane == 0 || plane == 1) && gl_format) {
            switch (gl_format) {
            case 0x41303038: /* A008 */
            case 0x4c303038: view_element = 1; break; /* L008 */
            case 0x32433038: /* 2C08 */
            case 0x4c353635: view_element = 2; break; /* L565 */
            case 0x52474241: /* RGBA */
            case 0x42475241: view_element = 4; break; /* BGRA */
            default: break;
            }
        }
        /* Preserve the existing whole-NV12-to-RGB sampling path. A full-size
         * RGB request cannot be a packed byte view of the luma plane. */
        if (view_element == 4 && view_width == width && view_height == height &&
            view_width > stride / view_element) {
            view_element = 0;
        }
        if (view_element) {
            base = plane ? uv : base;
            stride = plane ? uvstride : stride;
            unsigned plane_width = p_IOSurfaceGetWidthOfPlane ? p_IOSurfaceGetWidthOfPlane(surface, plane)
                  : plane ? (width + 1) / 2 : width;
            unsigned plane_height = p_IOSurfaceGetHeightOfPlane ? p_IOSurfaceGetHeightOfPlane(surface, plane)
                   : plane ? (height + 1) / 2 : height;
            /* Camera stabilization packs four luma bytes, or two CbCr
             * pairs, into each RGBA texel. Its texture dimensions describe
             * that view, not the full IOSurface's pixel dimensions. */
            width = view_width ? view_width : plane_width;
            height = view_height ? view_height : plane_height;
            if (!width || !height || width > stride / view_element || height > plane_height) {
                p_IOSurfaceUnlock(surface, surface_lock_flags, 0);
                return 0;
            }
            format = gl_format;
            uv = uvstride = 0;
        }
    }
    if (format == CA_FOURCC_Y420 && p_IOSurfaceGetPlaneCount && p_IOSurfaceGetPlaneCount(surface) == 3 &&
        p_IOSurfaceGetBaseAddressOfPlane && p_IOSurfaceGetBytesPerRowOfPlane) {
        base = (unsigned)p_IOSurfaceGetBaseAddressOfPlane(surface, 0);
        stride = p_IOSurfaceGetBytesPerRowOfPlane(surface, 0);
        uv = (unsigned)p_IOSurfaceGetBaseAddressOfPlane(surface, 1);
        uvstride = p_IOSurfaceGetBytesPerRowOfPlane(surface, 1);
        cr = (unsigned)p_IOSurfaceGetBaseAddressOfPlane(surface, 2);
    }
    /* The format is the host's to judge (gles_bind_surface). The geometry is screened here, since the host reads the
     * rows: each row's pixels only, not its stride, because the allocation can end with the last row's pixels
     * (6.1.6's backboardd: the padding was the next, unmapped page). Without the element size, a byte a pixel; the
     * host faults in the rest. */
    int readable = width && height;   /* the size limit is the host's too (Exit Strategy: a 2240x416 layer) */
    if (format == 0x34323076 || format == 0x34323066) {
        readable = readable && uv && !(width & 1) && !(height & 1) &&
            surface_fault_read(base, stride, height, width) &&
            surface_fault_read(uv, uvstride, height / 2, width);
    } else if (format == CA_FOURCC_Y420) {
        readable = readable && uv && cr && !(width & 1) && !(height & 1) &&
            surface_fault_read(base, stride, height, width) &&
            surface_fault_read(uv, uvstride, height / 2, width / 2) &&
            surface_fault_read(cr, uvstride, height / 2, width / 2);
    } else {
        unsigned element = view_element ? view_element :
            p_IOSurfaceGetBytesPerElement ? p_IOSurfaceGetBytesPerElement(surface) : 0;
        unsigned long long row = (unsigned long long)width * (element ? element : 1);
        readable = readable && !uv &&
            surface_fault_read(base, stride, height, row < stride ? (unsigned)row : stride);
    }
    if (!readable) {
        static unsigned rejected;
        char fourcc[5];
        if (rejected++ < 8) {
            w("[mbxshim] rejected texture surface format="); wx(format);
            w(" size="); wd(width); w("x"); wd(height);
            w(" stride="); wd(stride); w(" base="); wx(base); w("\n");
        }
        refused("surface:", fourcc_text(format, fourcc), ~0u);
        p_IOSurfaceUnlock(surface, surface_lock_flags, 0);
        return 0;
    }
    /* The kernel's ID lets the host keep the surface's pages for its lifetime, as the
     * GPU's MMU does, instead of finding them through this process's mappings. */
    result = qc(GLES_OP_BIND_SURFACE, gc, cr ? 10 : 9,
                A(target,base,stride,width,height,format,uv,uvstride,
                  p_IOSurfaceGetID ? p_IOSurfaceGetID(surface) : 0, cr)) == 0;
    p_IOSurfaceUnlock(surface, surface_lock_flags, 0);
    return result;
}

/*
 * GLESBindView is the 1.x front end's drawable path (opengles.c has fe_bind_layer): hand CA a block, and it calls
 * back with the layer's surfaces.
 */
static int GLESBindView(void *gc, void *drawable, void *ifmt, void *flags)
{
    void **vt = drawable;
    ca_view_t *v;
    unsigned f = (unsigned)(unsigned long)ifmt;
    /* Always a 32-bit surface, even for an app that asked for RGB565: the host renders 32-bit, and CA composites no
     * 16-bit surface of ours (3.1.3: Angry Birds, Labyrinth). */
    unsigned fourcc = CA_FOURCC_BGRA;
    int r;

    (void)flags;
    w("[mbxshim] GLESBindView drawable="); wx((unsigned long)drawable);
    w(" internalformat="); wx(f); w("\n");

    iosurface_init();
    v = ca_view_for_gc(gc, drawable != 0);
    if (v) ca_detach_view(v);
    /* A NULL drawable releases storage, as in the original engine. */
    if (!drawable) return 1;
    if (!v) {
        w("[mbxshim] GLESBindView: no free view slot\n");
        refused("view:", "no-slot", ~0u);
        return 0;
    }
    v->gc = gc;
    v->block[0] = v->block;      /* handed back to us as createBuffer's arg0 */
    v->block[1] = (void *)ca_create_buffer;
    v->block[2] = (void *)ca_destroy_buffer;
    v->block[3] = 0;
    v->block[4] = 0;
    v->block[5] = gc;            /* +0x14 in the engine's block */
    v->block[6] = 0;
    v->block[7] = 0;

    r = ((ca_bind_fn)vt[1])(drawable, fourcc, v->block);
    w("[mbxshim]   drawable->bind(fourcc="); wx(fourcc); w(") -> "); wd((unsigned)r);
    w("\n");
    if (!r) {
        ca_view_t empty = {0};
        *v = empty;
        refused("ca:", "bind", ~0u);
        return 0;
    }
    v->drawable = drawable;

    /* The first buffer is asked for inside the bind, as the stock engine does: that makes CA announce its surfaces. */
    v->need_buffer = 1;
    if (!ca_next_buffer(v)) {
        ca_detach_view(v);
        w("[mbxshim]   bind failed: no buffer from the drawable\n");
        return 0;
    }
    /* Storage follows the accepted CA layer, not the physical panel. Tell the
     * host before the app queries its renderbuffer size or draws into it.
     * Older hosts ignore this new operation and retain their legacy size. The
     * format the app asked for goes too: a 565 drawable has no alpha. */
    if (qc(GLES_OP_DRAWABLE_STORAGE, gc, 3, A(v->width, v->height, f)) < 0) {
        ca_detach_view(v);
        return 0;
    }
    return 1;
}

/* 7E18 0x1d020 returns one after waiting for the bound texture. Returning
 * zero falsely reports a failure, including when no GPU work is pending. */
static int GLESFinishTexture(void *gc, unsigned target)
{
    if (target != 0x0de1 && target != 0x84f5) return 0;
    return qc(89, gc, 0, A(0)) == 0;
}

/* The frame goes into the surface CoreAnimation gave this GC, for CA to composite. A GC with no layer (a direct-trap
 * test) is blitted to the panel instead, where anything CA draws next covers it. */
static int GLESPresentView(void *gc, void *view)
{
    ca_view_t *v = ca_view_for_gc(gc, 0);

    (void)view;

    ca_next_buffer(v);

    if (v && v->ref && v->base) {
        int rr;
        unsigned lockseed = 0;
        long long r;

        /* CoreSurface is already mapped by createBuffer until destroyBuffer.
         * Keep IOSurface's existing per-frame lock contract. */
        if (!surface_is_core && p_IOSurfaceLock) {
            p_IOSurfaceLock(v->ref, 0, &lockseed);
        }
        /* CA may move a surface between frames. */
        if (p_IOSurfaceGetBaseAddress) {
            v->base =
                (unsigned)(unsigned long)p_IOSurfaceGetBaseAddress(v->ref);
        }
        r = qc(GLES_OP_PRESENT_SURFACE, gc, 5,
               A(v->base, v->stride, v->width,
                 v->height, v->format));
        if (!surface_is_core && p_IOSurfaceUnlock) {
            p_IOSurfaceUnlock(v->ref, 0, &lockseed);
        }
        if (r != 0) {
            return 0;
        }

        /* Until this call CA has no reason to composite the frame. */
        if (v->drawable) {
            void **vt = v->drawable;
            rr = ((ca_present_fn)vt[4])(v->drawable, 1);
            v->need_buffer = 1;
            /* A tally, not only the first: a layer CA later drops presents fine at first. */
            if (rr) present_ok++; else present_fail++;
            if (!present_logged || (present_ok + present_fail) % 300 == 0) {
                present_logged = 1;
                w("[mbxshim] present tally: ok="); wd(present_ok);
                w(" failed="); wd(present_fail);
                w(" (last -> "); wd((unsigned)rr); w(")\n");
            }
            return rr != 0;
        }
        return 1;
    }

    qc(GLES_OP_PRESENT, gc, 0, A(0));
    return 1;
}

#include "gles_dispatch.c"
