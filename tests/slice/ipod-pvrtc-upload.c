/* Actual PVRTC upload/replacement handlers against CGL, with guarded guest bytes.
 * The production decoder is C++, which the runner's C build cannot take, so main() builds it into a
 * sanitized dylib in the scratch directory and ltm_pvrtc_decode forwards to it.
 *
 * SLICE:types hw/arm/gles-host.c range } GLESSurface; | typedef struct {\n#if
 * SLICE hw/arm/gles-host.c range #define PVRTC_RGB_4BPP | /*\n * The paletted formats:
 * SLICE hw/arm/gles-host.c define GLES_PRIVATE_NAME
 * SLICE hw/arm/gles-host.c define GLES_MAX_GPU_BYTES
 * SLICE hw/arm/gles-host.c fn gles_level_key
 * SLICE hw/arm/gles-host.c range /* Bytes held by every buffer object | /*\n * Grow-and-keep
 * SLICE hw/arm/gles-host.c range /* ---------------------------------------------------------- GPU memory | /*\n * Profiling and strictness
 * SLICE hw/arm/gles-host.c fn gles_unpack_tight gles_guest_name_ok gles_guest_names
 * SLICE hw/arm/gles-host.c range static GLESPVRTC *gles_pvrtc_texture( | /* IOSurface-backed textures
 * SLICE:snap hw/arm/gles-host-snapshot.c.inc range typedef struct { GByteArray | /* ---- per-context GL state
 * SLICE:snap hw/arm/gles-host-snapshot.c.inc define SNAP_SCAN_GAP
 * SLICE:snap hw/arm/gles-host.c range static GHashTable *gles_texture_names; | static bool gles_guest_names(
 * SLICE:snap hw/arm/gles-host-snapshot.c.inc fn snap_scan_textures snap_put_packed snap_put_textures snap_texture_ifmt snap_get_textures
 * SLICE:cases hw/arm/gles-host.c range case GLES_SLOT_COMPRESSED_TEX_SUB_IMAGE_2D: | case GLES_SLOT_ALPHA_FUNC:
 * PKG glib-2.0
 * CFLAGS -framework OpenGL -I$ROOT/hw/arm
 */
#define GL_SILENCE_DEPRECATION
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>
#include <glib.h>
#include <assert.h>
#include "powervr/pvrtc.h"
#include <stdbool.h>
#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define GLES_MAX_NAMES 65536u
#define GLES_SLOT_COMPRESSED_TEX_SUB_IMAGE_2D 1
#define GLES_SLOT_DELETE_TEXTURES 2
typedef int CPUState;
static uint32_t ldl_le_p(const uint8_t*p) {return p[0]|p[1]<<8|p[2]<<16|(uint32_t)p[3]<<24;}
/* The types slice opens on the end of GLESSurface and its layout check, which this check does not need. */
#define QEMU_BUILD_BUG_ON(x)
typedef struct { int unused;
#include "types.h"
typedef struct {GHashTable *pvrtc,*packed,*surfaces,*charged,*own_charged; GLESPVRTC default_pvrtc; GLenum error;} State;
static State first, second, *current=&first;
#define gh (*current)
static uint8_t *guest, *decoded;
static size_t guest_size;
static unsigned fetches;
static GLuint deleted;
static int64_t gles_reject(GLenum e) {if (!gh.error) gh.error=e; return -1;}
static const uint8_t *gles_fetch_texels(CPUState*c,uint32_t addr,size_t size,const char*label) {
    fetches++; assert(size==guest_size); return addr==1 ? guest : NULL;
}
static uint8_t *gles_decode_buf(size_t n) {free(decoded); return decoded=malloc(n);}
static void gles_report_decode(uint32_t f,uint32_t w,uint32_t h,const uint8_t*d) {}
static int gles_guest_rw(CPUState*c,uint32_t addr,void*d,size_t n,bool write) {
    assert(addr==2 && !write && n==sizeof(deleted)); memcpy(d,&deleted,n);return 0;
}
static bool gles_refuse(const char *fmt,...) {return true;} /* gles-host.c counts and returns true */
static void gles_debug_texture(GLenum target) {(void)target;}
#include <dlfcn.h>
static bool (*decoder)(const uint8_t *, uint32_t, uint32_t, int, bool, bool, uint8_t *);
bool ltm_pvrtc_decode(const uint8_t *src, uint32_t width, uint32_t height, int bpp, bool alpha, bool padded, uint8_t *dst)
{
    return decoder(src, width, height, bpp, alpha, padded, dst);
}
static void load_decoder(void)
{
    char command[4096];
    int dir = (int)(strrchr(__FILE__, '/') - __FILE__);   /* the runner compiles this file by absolute path */
    snprintf(command, sizeof(command), "xcrun clang++ -std=gnu++17 -g -fsanitize=address,undefined "
             "-fno-sanitize-recover=all -dynamiclib '%.*s/../../hw/arm/powervr/pvrtc.cpp' -o pvrtc.dylib", dir, __FILE__);
    assert(!system(command));
    void *dylib = dlopen("./pvrtc.dylib", RTLD_NOW);
    assert(dylib);
    decoder = (bool (*)(const uint8_t *, uint32_t, uint32_t, int, bool, bool, uint8_t *))dlsym(dylib, "ltm_pvrtc_decode");
    assert(decoder);
}
static int64_t gles_pvrtc_store(uint32_t target, uint32_t level, uint32_t format, uint32_t w, uint32_t h, uint32_t size,
                                const uint8_t *src, bool replace);
#include "slice.h"
static void gles_surface_forget(GLenum target) { (void)target; }   /* no IOSurfaces here */
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define gles_fixed_host() true
#include "snap.h"
/* A saved state keeps a PVRTC level as the guest sent it, and a load decodes it to the same pixels; a level written over
 * since is saved as what it became. */
static void snapshot_round_trip(void)
{
    GLuint name;
    uint8_t before[16 * 16 * 4], small[8 * 8 * 4], after[16 * 16 * 4], grey[8 * 8 * 4];
    memset(grey, 99, sizeof(grey));
    gh.packed = g_hash_table_new_full(NULL, NULL, NULL, g_free);
    glGenTextures(1, &name);
    glBindTexture(GL_TEXTURE_2D, name);
    free(guest); guest = malloc(guest_size = 16 * 16 / 2);
    for (size_t i = 0; i < guest_size; i++) guest[i] = i * 37 + (i % 8 == 5 || i % 8 == 7 ? 128 : 0);
    assert(!gles_pvrtc_upload(NULL, GL_TEXTURE_2D, 0, PVRTC_RGBA_4BPP, 16, 16, 0, guest_size, 1, false));
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, before);
    guest_size = 32;
    assert(!gles_pvrtc_upload(NULL, GL_TEXTURE_2D, 1, PVRTC_RGBA_4BPP, 8, 8, 0, guest_size, 1, false));
    for (int written = 0; written < 2; written++) {
        SnapW w = { g_byte_array_new() };
        if (written) {
            gles_texture_begin();
            glTexImage2D(GL_TEXTURE_2D, 1, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, grey);
            assert(!gles_texture_end(GL_TEXTURE_2D, 1, (GLESPVRTCLevel){ 0 }));
        }
        glGetTexImage(GL_TEXTURE_2D, 1, GL_RGBA, GL_UNSIGNED_BYTE, small);
        assert(!written || !memcmp(small, grey, sizeof(grey)));
        snap_put_textures(&w);
        assert(memmem(w.b->data, w.b->len, guest, 128));
        assert(!memmem(w.b->data, w.b->len, before, sizeof(before)));
        glDeleteTextures(1, &name);
        g_hash_table_remove_all(gh.packed);
        SnapR r = { w.b->data, w.b->len, 0, false };
        snap_get_textures(&r);
        assert(!r.bad && r.off == r.n && glIsTexture(name));
        glBindTexture(GL_TEXTURE_2D, name);
        glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, after);
        assert(!memcmp(before, after, sizeof(before)));
        glGetTexImage(GL_TEXTURE_2D, 1, GL_RGBA, GL_UNSIGNED_BYTE, after);
        assert(!memcmp(small, after, sizeof(small)));
        assert(gles_packed_level(name, 0) && (gles_packed_level(name, 1) == NULL) == written);
        g_byte_array_free(w.b, true);
    }
    /* blocks cut short do not reach the decoder */
    SnapW w = { g_byte_array_new() };
    const uint32_t head[] = { 1, name, GL_TEXTURE_2D, GL_LINEAR, GL_LINEAR, GL_REPEAT, GL_REPEAT, 0, 0, 1, 16, 16, PVRTC_RGBA_4BPP };
    for (unsigned i = 0; i < ARRAY_SIZE(head); i++) sw32(&w, head[i]);
    swbytes(&w, guest, 31);
    sw32(&w, 0);
    SnapR r = { w.b->data, w.b->len, 0, false };
    g_hash_table_remove_all(gh.packed);
    snap_get_textures(&r);
    assert(!r.bad && !gles_packed_level(name, 0));
    g_byte_array_free(w.b, true);
    glDeleteTextures(1, &name);
    g_clear_pointer(&gh.packed, g_hash_table_destroy);
}
static int64_t dispatch(unsigned slot,const uint32_t*a) {CPUState*cpu=NULL;switch(slot) {
#include "cases.h"
default: abort();}}
static void words(size_t count) {
    free(guest);guest_size=count*8;guest=malloc(guest_size);
    for(size_t i=0;i<count;i++) {uint32_t v[2]={0,0xfffffffe};memcpy(guest+i*8,v,8);}
}
static int upload(unsigned w,unsigned h,unsigned size,unsigned level,unsigned border,unsigned data) {
    return gles_pvrtc_upload(NULL,GL_TEXTURE_2D,level,PVRTC_RGBA_4BPP,w,h,border,size,data,false);
}
static void expect_error(GLenum e) {assert(gh.error==e);gh.error=0;assert(glGetError()==GL_NO_ERROR);}
int main(void) {
    load_decoder();
    CGLPixelFormatAttribute attrs[]={kCGLPFAAccelerated,0}; CGLPixelFormatObj format;
    GLint count; CGLContextObj ctx,other;
    assert(!CGLChoosePixelFormat(attrs,&format,&count));
    assert(!CGLCreateContext(format,NULL,&ctx));assert(!CGLCreateContext(format,ctx,&other));
    CGLDestroyPixelFormat(format);assert(!CGLSetCurrentContext(ctx));
    snapshot_round_trip();
    GLuint texture;glGenTextures(1,&texture);glBindTexture(GL_TEXTURE_2D,texture);
    words(4);
    assert(!gles_pvrtc_upload(NULL,GL_TEXTURE_2D,0,PVRTC_RGB_4BPP,8,8,0,32,1,false));
    GLint internal;glGetTexLevelParameteriv(GL_TEXTURE_2D,0,GL_TEXTURE_ALPHA_SIZE,&internal);
    assert(internal==0); /* RGB texture-env semantics must preserve fragment alpha. */
    fetches=0;assert(!upload(8,8,32,0,0,1));assert(fetches==1);
    assert(gles_pvrtc_texture(false)->levels[0].format==PVRTC_RGBA_4BPP);
    assert(upload(8,8,31,0,0,1)==-1);expect_error(GL_INVALID_VALUE);
    assert(upload(8,8,33,0,0,1)==-1);expect_error(GL_INVALID_VALUE);
    assert(upload(8,8,32,0,1,1)==-1);expect_error(GL_INVALID_VALUE);
    assert(upload(3,8,32,0,0,1)==-1);expect_error(GL_INVALID_VALUE);
    assert(upload(8,8,32,13,0,1)==-1);expect_error(GL_INVALID_VALUE);
    assert(upload(8192,8,32,0,0,1)==-1);expect_error(GL_INVALID_VALUE);
    assert(upload(8,8,32,UINT32_MAX,0,1)==-1);expect_error(GL_INVALID_VALUE);
    assert(fetches==1); /* Reject before touching a guest pointer. */
    assert(gles_pvrtc_upload(NULL,GL_TEXTURE_3D,0,PVRTC_RGBA_4BPP,8,8,0,32,1,false)==-1);
    expect_error(GL_INVALID_ENUM);
    /* A cube map's six faces (Epic Citadel's environment map): each takes its own picture and its own charge;
     * replacing part of a face is refused, as only 2D levels are tracked. */
    GLuint cube;glGenTextures(1,&cube);glBindTexture(GL_TEXTURE_CUBE_MAP,cube);
    uint8_t faces[6][8*8*4],face_px[8*8*4];uint64_t held=gles_held_bytes;
    for(unsigned f=0;f<6;f++) {
        words(4);for(unsigned i=0;i<4;i++) {uint32_t c=0x80008000u|(f*5u)<<10|(31u-f*5u)<<5|(f*5u)<<21;memcpy(guest+8*i+4,&c,4);}
        assert(!gles_pvrtc_upload(NULL,GL_TEXTURE_CUBE_MAP_POSITIVE_X+f,0,PVRTC_RGBA_4BPP,8,8,0,32,1,false));
        memcpy(faces[f],decoded,sizeof(faces[f]));
        assert(!f || memcmp(faces[f],faces[f-1],sizeof(faces[f])));
    }
    assert(gles_held_bytes-held==6*8*8*4);
    for(unsigned f=0;f<6;f++) {
        glGetTexImage(GL_TEXTURE_CUBE_MAP_POSITIVE_X+f,0,GL_RGBA,GL_UNSIGNED_BYTE,face_px);
        assert(!memcmp(face_px,faces[f],sizeof(face_px)));
    }
    assert(gles_pvrtc_upload(NULL,GL_TEXTURE_CUBE_MAP_NEGATIVE_Z,0,PVRTC_RGBA_4BPP,8,8,0,32,1,true)==-1);
    expect_error(GL_INVALID_ENUM);
    assert(gles_pvrtc_upload(NULL,GL_TEXTURE_CUBE_MAP,0,PVRTC_RGBA_4BPP,8,8,0,32,1,false)==-1);
    expect_error(GL_INVALID_ENUM);
    glDeleteTextures(1,&cube);glBindTexture(GL_TEXTURE_2D,texture);
    uint32_t a[]={GL_TEXTURE_2D,0,0,0,8,8,PVRTC_RGBA_4BPP,32,1};
    assert(!dispatch(1,a));a[2]=1;assert(dispatch(1,a)==-1);expect_error(GL_INVALID_OPERATION);a[2]=0;
    a[4]=4;assert(dispatch(1,a)==-1);expect_error(GL_INVALID_OPERATION);a[4]=8;
    a[6]=PVRTC_RGB_4BPP;assert(dispatch(1,a)==-1);expect_error(GL_INVALID_OPERATION);a[6]=PVRTC_RGBA_4BPP;
    a[6]=GL_RGBA;assert(dispatch(1,a)==-1);expect_error(GL_INVALID_ENUM);a[6]=PVRTC_RGBA_4BPP;
    /* Standard padding has twiddled stride two even for a single row. */
    uint32_t endpoints[]={0x8000u|(31u<<10),0x8000u|(31u<<5),0x8000u|0x1e,0xfffe};
    for(unsigned i=0;i<4;i++)memcpy(guest+8*i+4,&endpoints[i],4);
    assert(!upload(8,4,32,0,0,1));uint8_t pixels[8*8*4];
    glGetTexImage(GL_TEXTURE_2D,0,GL_RGBA,GL_UNSIGNED_BYTE,pixels);
    unsigned at=(2*8+6)*4;assert(pixels[at]==0 && pixels[at+1]==0 && pixels[at+2]==255);
    words(1);assert(!upload(1,1,8,0,0,1)); /* Compact driver mip. */
    words(4);assert(!upload(1,1,32,0,0,1)); /* Standard padded mip. */
    assert(!upload(8,8,32,0,0,1));assert(!gles_generate_mipmap(GL_TEXTURE_2D));
    assert(gles_pvrtc_texture(false)->levels[2].width==2);
    words(1);a[1]=2;a[4]=a[5]=2;a[7]=8;assert(!dispatch(1,a));
    /* Named metadata shares with native textures, default texture does not. */
    second.pvrtc=first.pvrtc;current=&second;assert(!CGLSetCurrentContext(other));
    glBindTexture(GL_TEXTURE_2D,texture);assert(!dispatch(1,a));
    glBindTexture(GL_TEXTURE_2D,0);assert(dispatch(1,a)==-1);expect_error(GL_INVALID_OPERATION);
    glBindTexture(GL_TEXTURE_2D,texture);
    /* A successful uncompressed redefinition invalidates compressed identity. */
    gles_texture_begin();glTexImage2D(GL_TEXTURE_2D,2,GL_RGBA,2,2,0,GL_RGBA,GL_UNSIGNED_BYTE,NULL);
    assert(!gles_texture_end(GL_TEXTURE_2D,2,(GLESPVRTCLevel){0}));
    assert(dispatch(1,a)==-1);expect_error(GL_INVALID_OPERATION);
    /* Invalid GL mutations preserve both metadata and the guest's older error. */
    words(4);assert(!upload(8,8,32,0,0,1));
    glEnable(0xdead);gles_texture_begin();glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA,-1,8,0,GL_RGBA,GL_UNSIGNED_BYTE,NULL);
    assert(gles_texture_end(GL_TEXTURE_2D,0,(GLESPVRTCLevel){0})==-1);expect_error(GL_INVALID_ENUM);
    assert(gles_pvrtc_texture(false)->levels[0].width==8);
    deleted=texture;uint32_t del[]={1,2};assert(!dispatch(2,del));
    assert(!g_hash_table_lookup(first.pvrtc,GUINT_TO_POINTER(texture)));
    assert(!glIsTexture(texture));g_hash_table_destroy(first.pvrtc);
    free(guest);free(decoded);CGLSetCurrentContext(NULL);CGLReleaseContext(other);CGLReleaseContext(ctx);
    puts("PASS: PVRTC exact sizes/errors, compact/padded mips, full replacement, shared lifetime and native CGL pixels");
}
