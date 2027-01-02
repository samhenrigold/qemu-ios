/* Production CA drawable resizing, dimensions and full writeback on native CGL, and the drawable's charge
 * against the GPU memory cap.
 *
 * SLICE hw/arm/gles-host.c define GLES_MAX_GPU_BYTES
 * SLICE hw/arm/gles-host.c range /* The drawable's texels: | /* The physical LCD remains portrait.
 * SLICE hw/arm/gles-host.c range /* Bytes held by every buffer object | /*\n * Grow-and-keep
 * SLICE hw/arm/gles-host.c range /* ---------------------------------------------------------- GPU memory | /* ---------------------------------------------------------------- context
 * SLICE hw/arm/gles-host.c range #define GLES_PRIVATE_NAME | static bool gles_is_drawable(
 * SLICE hw/arm/gles-host.c fn gles_texture_begin gles_image_bytes gles_read_pixels gles_drawable_storage gles_present_to_surface
 * SLICE:query hw/arm/gles-host.c range case GLES_ID_glGetRenderbufferParameteriv: | case GLES_ID_glGetFramebufferAttachmentParameteriv:
 * PKG glib-2.0
 * CFLAGS -framework OpenGL
 */
#define GL_SILENCE_DEPRECATION
#include <OpenGL/OpenGL.h>
#define trace_event_get_state_backends(id) 0
#define TRACE_PRINTF(fn, ...) do { if (0) printf(__VA_ARGS__); } while (0)
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>
#include <glib.h>
#include <stdbool.h>
#include <stdint.h>
#include <inttypes.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#define GLES_ID_glGetRenderbufferParameteriv 670
#define GLES_SURFACE_BGRA32 0x42475241
#define GLES_SURFACE_RGBA32 0x52474241
#define GLES_SURFACE_RGB565 0x4c353635
#define GLES_BGRA_READ_TYPE GL_UNSIGNED_INT_8_8_8_8_REV
#define GLES_FB_WIDTH 320
#define GLES_FB_MAX 4096
#define GLES_FB_HEIGHT 480
#define GLES_MAX_TEX_BYTES ((size_t)4096*4096*4)
#define ARRAY_SIZE(a) (sizeof(a)/sizeof((a)[0]))
#define QEMU_BUILD_BUG_ON(x) _Static_assert(!(x), #x)
typedef struct { int unused; } CPUState;
typedef uint64_t hwaddr;
static struct {
 GHashTable *charged,*own_charged;
 GLuint fbo,tex,depth;
 uint32_t drawable_width,drawable_height,bound_framebuffer,bound_renderbuffer;
 uint8_t *readback;
 size_t readback_size;
 GHashTable *rb_sized;
 GLenum error;
 bool iosurface,fb_dirty,depth_cleared_this_frame,drawable_announced,drawable_rgb;
 uint64_t presents;
} gh;
#define RAM_BASE 0x10000000
static uint8_t ram[8*1024*1024];
static int cpu_memory_rw_debug(CPUState *cpu,uint64_t address,uint8_t *p,size_t n,int write)
{
 if(address<RAM_BASE || address+n>RAM_BASE+sizeof(ram))return -1;
 if(write)memcpy(ram+(address-RAM_BASE),p,n);else memcpy(p,ram+(address-RAM_BASE),n);
 return 0;
}
static int gles_guest_rw(CPUState *cpu,uint64_t va,void *buf,size_t n,bool write){return cpu_memory_rw_debug(cpu,va,buf,n,write);}
static bool gles_guest_fault_pending(void) {return false;} /* guest-gles.c: no fault armed on the host */
static int64_t gles_reject(GLenum error) {if(!gh.error)gh.error=error;return -1;}
static bool gles_refuse(const char *fmt, ...) {return true;}
static const char *gles_fourcc(uint32_t f, char out[12]) {snprintf(out,12,"%08x",f);return out;}
static GLuint gles_host_fbo(uint32_t name) {return name?name:gh.fbo;}
static void gles_drawable_depth_stencil(void) {}   /* ipod-gles-drawable-format.c */
static const uint8_t *gles_frame_lock(size_t *stride) {return NULL;}
static void gles_platform_frame_unlock(void) {}
static void gles_frame_end(void) {}
static void gles_note_scene(void) {}
static void gles_report_progress(void) {}
#include "slice.h"
static int64_t query(uint32_t *a,CPUState *cpu)
{
 switch(GLES_ID_glGetRenderbufferParameteriv) {
#include "query.h"
 }
 return -1;
}
static GLint dimension(GLenum pname)
{
 uint32_t a[]={GL_RENDERBUFFER_EXT,pname,RAM_BASE};
 assert(!query(a,NULL));
 return *(GLint *)ram;
}
static void check_pixels(unsigned width,unsigned height,unsigned format)
{
 unsigned bpp=format==GLES_SURFACE_RGB565?2:4;
 unsigned stride=width*bpp+12;
 memset(ram,0xa5,sizeof(ram));
 glBindFramebufferEXT(GL_FRAMEBUFFER_EXT,gh.fbo);
 glDisable(GL_SCISSOR_TEST);glClearColor(1,0,0,1);glClear(GL_COLOR_BUFFER_BIT);
 /* Distinct pixels at the far right and the top catch both crop and Y inversion. */
 glEnable(GL_SCISSOR_TEST);glScissor(width-1,0,1,height);
 glClearColor(0,1,0,1);glClear(GL_COLOR_BUFFER_BIT);
 glScissor(0,height-1,width,1);glClearColor(0,0,1,1);glClear(GL_COLOR_BUFFER_BIT);
 glDisable(GL_SCISSOR_TEST);
 glPixelStorei(GL_PACK_ALIGNMENT,8);
 assert(!gles_present_to_surface(NULL,RAM_BASE,stride,width,height,format));
 for(unsigned y=0;y<height;y++) {
  for(unsigned x=0;x<width;x++) {
   if(bpp==4) {
    uint8_t expected[4]={0,0,0,255};
    unsigned channel=y==0?2:x==width-1?1:0;
    if(format==GLES_SURFACE_BGRA32)channel=2-channel;
    expected[channel]=255;
    assert(!memcmp(ram+y*stride+x*bpp,expected,4));
   } else {
    uint16_t expected=y==0?0x001f:x==width-1?0x07e0:0xf800;
    assert(!memcmp(ram+y*stride+x*bpp,&expected,2));
   }
  }
  for(unsigned p=width*bpp;p<stride;p++)assert(ram[y*stride+p]==0xa5);
 }
 assert(ram[height*stride]==0xa5);
 assert(glGetError()==GL_NO_ERROR);
}
int main(void)
{
 CGLPixelFormatAttribute attrs[]={kCGLPFAAccelerated,0};
 CGLPixelFormatObj pf;GLint count;CGLContextObj context;
 assert(CGLChoosePixelFormat(attrs,&pf,&count)==kCGLNoError);
 assert(CGLCreateContext(pf,NULL,&context)==kCGLNoError);CGLDestroyPixelFormat(pf);
 assert(CGLSetCurrentContext(context)==kCGLNoError);
 gh.rb_sized=g_hash_table_new(g_direct_hash,g_direct_equal);
 GLuint texture,renderbuffer,offscreen;
 glGenTextures(1,&texture);glBindTexture(GL_TEXTURE_2D,texture);
 glGenRenderbuffersEXT(1,&renderbuffer);glBindRenderbufferEXT(GL_RENDERBUFFER_EXT,renderbuffer);
 glRenderbufferStorageEXT(GL_RENDERBUFFER_EXT,GL_RGBA8,17,23);
 gh.bound_renderbuffer=renderbuffer;
 glGenFramebuffersEXT(1,&offscreen);glBindFramebufferEXT(GL_FRAMEBUFFER_EXT,offscreen);
 gh.bound_framebuffer=offscreen;glViewport(3,5,71,93);
 unsigned sizes[][2]={{320,480},{480,320},{321,201},{320,480}};
 for(unsigned n=0;n<ARRAY_SIZE(sizes);n++) {
  unsigned width=sizes[n][0],height=sizes[n][1];
  assert(!gles_drawable_storage(width,height,false));
  GLint value,viewport[4];
  glGetIntegerv(GL_TEXTURE_BINDING_2D,&value);assert(value==texture);
  glGetIntegerv(GL_RENDERBUFFER_BINDING_EXT,&value);assert(value==renderbuffer);
  glGetIntegerv(GL_FRAMEBUFFER_BINDING_EXT,&value);assert(value==offscreen);
  glGetIntegerv(GL_VIEWPORT,viewport);assert(viewport[0]==3 && viewport[1]==5 && viewport[2]==71 && viewport[3]==93);
  assert(dimension(GL_RENDERBUFFER_WIDTH_EXT)==width);
  assert(dimension(GL_RENDERBUFFER_HEIGHT_EXT)==height);
  g_hash_table_add(gh.rb_sized,GUINT_TO_POINTER(renderbuffer));
  assert(dimension(GL_RENDERBUFFER_WIDTH_EXT)==17 && dimension(GL_RENDERBUFFER_HEIGHT_EXT)==23);
  g_hash_table_remove(gh.rb_sized,GUINT_TO_POINTER(renderbuffer));
  check_pixels(width,height,GLES_SURFACE_BGRA32);
  check_pixels(width,height,GLES_SURFACE_RGBA32);
  check_pixels(width,height,GLES_SURFACE_RGB565);
  glGetIntegerv(GL_FRAMEBUFFER_BINDING_EXT,&value);assert(value==offscreen);
  GLuint fbo=gh.fbo;
  assert(!gles_drawable_storage(width,height,false) && gh.fbo==fbo);
  assert(gles_drawable_storage(0,height,false)<0 && gh.fbo==fbo);
  assert(gles_drawable_storage(UINT32_MAX,height,false)<0 && gh.fbo==fbo);
  assert(gh.error==GL_INVALID_VALUE);gh.error=0;
 }
 /* A shim that never announces storage keeps the legacy panel-sized crop. */
 gh.drawable_announced=false;
 assert(!gles_present_to_surface(NULL,RAM_BASE,240*4,240,360,GLES_SURFACE_BGRA32));
 gh.drawable_announced=true;
 /* A resize while the actual drawable is bound rebinds its replacement. */
 glBindFramebufferEXT(GL_FRAMEBUFFER_EXT,gh.fbo);gh.bound_framebuffer=0;
 assert(!gles_drawable_storage(480,320,false));
 GLint value;glGetIntegerv(GL_FRAMEBUFFER_BINDING_EXT,&value);assert(value==gh.fbo);
 /* Host-private objects stay out of the guest's name range: an app that
    binds its first texture as 1 must not get the render target (issue 12). */
 assert(gh.tex>=GLES_PRIVATE_NAME && !gh.depth && gh.fbo>=GLES_PRIVATE_NAME);
 {GLuint next;glGenTextures(1,&next);assert(next<GLES_PRIVATE_NAME);glDeleteTextures(1,&next);}
 assert(glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT)==GL_FRAMEBUFFER_COMPLETE_EXT);
 assert(gles_present_to_surface(NULL,RAM_BASE,320*4,320,480,GLES_SURFACE_BGRA32)<0);
 /* A drawable larger than the readback buffer it has (a restore used to give every context a panel-sized one):
    the present refuses instead of reading 1024x1024 pixels into it. Here the buffer ends at an inaccessible page. */
 {
  assert(!gles_drawable_storage(1024,1024,false));
  size_t panel=(size_t)GLES_FB_WIDTH*GLES_FB_HEIGHT*4,page=getpagesize(),span=(panel+page-1)/page*page;
  uint8_t *map=mmap(NULL,span+page,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANON,-1,0);
  assert(map!=MAP_FAILED && !mprotect(map+span,page,PROT_NONE));
  uint8_t *saved=gh.readback;size_t saved_size=gh.readback_size;
  gh.readback=map+span-panel;gh.readback_size=panel;
  assert(gles_present_to_surface(NULL,RAM_BASE,1024*4,1024,1024,GLES_SURFACE_BGRA32)<0);
  gh.readback=saved;gh.readback_size=saved_size;munmap(map,span+page);
 }
 /* The drawable is charged against GLES_MAX_GPU_BYTES (color and readback): one byte past the cap is
    GL_OUT_OF_MEMORY with the old drawable kept, at the cap it is made, and a smaller one gives the difference back. */
 {
  uint64_t big=(uint64_t)2048*2048*8;
  assert(gles_held_bytes==(uint64_t)1024*1024*8);
  gles_buffer_bytes=GLES_MAX_GPU_BYTES-big+1;
  GLuint fbo=gh.fbo;
  assert(gles_drawable_storage(2048,2048,false)<0 && gh.error==GL_OUT_OF_MEMORY);
  assert(gh.fbo==fbo && gh.drawable_width==1024 && gles_held_bytes==(uint64_t)1024*1024*8);
  gh.error=0;gles_buffer_bytes--;
  assert(!gles_drawable_storage(2048,2048,false) && gh.drawable_width==2048 && gles_held_bytes==big);
  gles_buffer_bytes=0;
  assert(!gles_drawable_storage(320,480,false) && gles_held_bytes==(uint64_t)320*480*8);
 }
 glDeleteTextures(1,&gh.tex);glDeleteRenderbuffersEXT(1,&gh.depth);glDeleteFramebuffersEXT(1,&gh.fbo);
 glDeleteTextures(1,&texture);glDeleteRenderbuffersEXT(1,&renderbuffer);glDeleteFramebuffersEXT(1,&offscreen);
 g_free(gh.readback);g_hash_table_destroy(gh.rb_sized);
 CGLSetCurrentContext(NULL);CGLDestroyContext(context);
 puts("PASS: CA portrait/landscape/odd-sized storage, renderbuffer sizes, full writeback and GL state preservation");
}
