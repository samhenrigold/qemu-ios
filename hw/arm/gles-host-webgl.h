/* The GL the bridge calls in a browser (gles-host-webgl.c): OpenGL ES 1.1 on WebGL 2, in place of gles-host-angle-gl.h's
 * entry points into ANGLE. The programmable pipeline's names raise GL_INVALID_OPERATION, as in any ES 1.1 context. */
#ifndef HW_ARM_GLES_HOST_WEBGL_H
#define HW_ARM_GLES_HOST_WEBGL_H

#define GL_GLEXT_PROTOTYPES 1
#include <GLES/gl.h>
#include <GLES/glext.h>
#include <GLES3/gl3.h>

typedef struct Es1Context Es1Context;

/* Whether the page gives WebGL 2. Starts the thread that draws. */
bool es1_available(void);
Es1Context *es1_create(Es1Context *share);
void es1_destroy(Es1Context *c);
void es1_make_current(Es1Context *c);
int es1_none(void);
void es1_draw_tex(const float quad[5], const GLint *const crop[], unsigned units);
/* Texture `name`'s level 0 as BGRA rows, first row first, waiting for the drawing before it. */
bool es1_read_texture(Es1Context *c, GLuint name, uint32_t w, uint32_t h, uint8_t *bgra);
/* A picture the panel scans out: a texture of a context, or with no context one of our own, named by `name` (es1_new_picture).
 * Its first row is at the top, its last with `flip`. rotation is the display controller's: 0, or 1 or 3 for a landscape
 * picture on the portrait panel. */
typedef struct {
    Es1Context *context;
    GLuint name;
    bool flip;
    int x, y, w, h, rotation;
} Es1Plane;
/* Planes 0 and 1 on the page's canvas over black, the second by its alpha, premultiplied; one with no name is not there.
 * lut, if given, is then applied to each channel. */
void es1_present(const Es1Plane planes[2], const uint8_t (*lut)[256]);
GLuint es1_new_picture(void);
/* Whether the browser takes PVRTC for this level of the bound texture. */
bool es1_takes_pvrtc(GLint level, GLsizei w, GLsizei h);
void es1_set_picture(GLuint name, const void *bgra, int w, int h);
/* Texture `from` of a context as it is now, into the picture. */
void es1_copy_picture(GLuint name, Es1Context *c, GLuint from, int w, int h);
/* Its rows as BGRA, waiting for the drawing before it. */
void es1_read_picture(GLuint name, int w, int h, uint8_t *bgra);

extern __typeof__(glActiveTexture) es1_glActiveTexture;
extern __typeof__(glAlphaFunc) es1_glAlphaFunc;
extern __typeof__(glBindFramebufferOES) es1_glBindFramebufferOES;
extern __typeof__(glBindRenderbufferOES) es1_glBindRenderbufferOES;
extern __typeof__(glBindTexture) es1_glBindTexture;
extern __typeof__(glBlendEquation) es1_glBlendEquation;
extern __typeof__(glBlendEquationSeparate) es1_glBlendEquationSeparate;
extern __typeof__(glBlendFunc) es1_glBlendFunc;
extern __typeof__(glBlendFuncSeparate) es1_glBlendFuncSeparate;
extern __typeof__(glCheckFramebufferStatusOES) es1_glCheckFramebufferStatusOES;
extern __typeof__(glClear) es1_glClear;
extern __typeof__(glClearColor) es1_glClearColor;
extern __typeof__(glClearDepthf) es1_glClearDepthf;
extern __typeof__(glClearStencil) es1_glClearStencil;
extern __typeof__(glClientActiveTexture) es1_glClientActiveTexture;
extern __typeof__(glClipPlanef) es1_glClipPlanef;
extern __typeof__(glColor4f) es1_glColor4f;
extern __typeof__(glColor4ub) es1_glColor4ub;
extern __typeof__(glColorMask) es1_glColorMask;
extern __typeof__(glColorPointer) es1_glColorPointer;
extern __typeof__(glCopyTexImage2D) es1_glCopyTexImage2D;
extern __typeof__(glCopyTexSubImage2D) es1_glCopyTexSubImage2D;
extern __typeof__(glCullFace) es1_glCullFace;
extern __typeof__(glDeleteFramebuffersOES) es1_glDeleteFramebuffersOES;
extern __typeof__(glDeleteRenderbuffersOES) es1_glDeleteRenderbuffersOES;
extern __typeof__(glDeleteTextures) es1_glDeleteTextures;
extern __typeof__(glDepthFunc) es1_glDepthFunc;
extern __typeof__(glDepthMask) es1_glDepthMask;
extern __typeof__(glDepthRangef) es1_glDepthRangef;
extern __typeof__(glDisable) es1_glDisable;
extern __typeof__(glDisableClientState) es1_glDisableClientState;
extern __typeof__(glDrawArrays) es1_glDrawArrays;
extern __typeof__(glDrawElements) es1_glDrawElements;
extern __typeof__(glEnable) es1_glEnable;
extern __typeof__(glEnableClientState) es1_glEnableClientState;
extern __typeof__(glFinish) es1_glFinish;
extern __typeof__(glFlush) es1_glFlush;
extern __typeof__(glFogf) es1_glFogf;
extern __typeof__(glFogfv) es1_glFogfv;
extern __typeof__(glFramebufferRenderbufferOES) es1_glFramebufferRenderbufferOES;
extern __typeof__(glFramebufferTexture2DOES) es1_glFramebufferTexture2DOES;
extern __typeof__(glFrontFace) es1_glFrontFace;
extern __typeof__(glFrustumf) es1_glFrustumf;
extern __typeof__(glGenerateMipmapOES) es1_glGenerateMipmapOES;
extern __typeof__(glGenFramebuffersOES) es1_glGenFramebuffersOES;
extern __typeof__(glGenRenderbuffersOES) es1_glGenRenderbuffersOES;
extern __typeof__(glGenTextures) es1_glGenTextures;
extern __typeof__(glGetBooleanv) es1_glGetBooleanv;
extern __typeof__(glGetClipPlanef) es1_glGetClipPlanef;
extern __typeof__(glGetError) es1_glGetError;
extern __typeof__(glGetFloatv) es1_glGetFloatv;
extern __typeof__(glGetFramebufferAttachmentParameterivOES) es1_glGetFramebufferAttachmentParameterivOES;
extern __typeof__(glGetIntegerv) es1_glGetIntegerv;
extern __typeof__(glGetLightfv) es1_glGetLightfv;
extern __typeof__(glGetMaterialfv) es1_glGetMaterialfv;
extern __typeof__(glGetRenderbufferParameterivOES) es1_glGetRenderbufferParameterivOES;
extern __typeof__(glGetString) es1_glGetString;
extern __typeof__(glGetTexEnvfv) es1_glGetTexEnvfv;
extern __typeof__(glGetTexEnviv) es1_glGetTexEnviv;
extern __typeof__(glGetTexParameterfv) es1_glGetTexParameterfv;
extern __typeof__(glGetTexParameteriv) es1_glGetTexParameteriv;
extern __typeof__(glHint) es1_glHint;
extern __typeof__(glIsEnabled) es1_glIsEnabled;
extern __typeof__(glIsFramebufferOES) es1_glIsFramebufferOES;
extern __typeof__(glIsRenderbufferOES) es1_glIsRenderbufferOES;
extern __typeof__(glIsTexture) es1_glIsTexture;
extern __typeof__(glLightf) es1_glLightf;
extern __typeof__(glLightfv) es1_glLightfv;
extern __typeof__(glLightModelf) es1_glLightModelf;
extern __typeof__(glLightModelfv) es1_glLightModelfv;
extern __typeof__(glLineWidth) es1_glLineWidth;
extern __typeof__(glLoadIdentity) es1_glLoadIdentity;
extern __typeof__(glLoadMatrixf) es1_glLoadMatrixf;
extern __typeof__(glLogicOp) es1_glLogicOp;
extern __typeof__(glMaterialf) es1_glMaterialf;
extern __typeof__(glMaterialfv) es1_glMaterialfv;
extern __typeof__(glMatrixMode) es1_glMatrixMode;
extern __typeof__(glMultiTexCoord4f) es1_glMultiTexCoord4f;
extern __typeof__(glMultMatrixf) es1_glMultMatrixf;
extern __typeof__(glNormal3f) es1_glNormal3f;
extern __typeof__(glNormalPointer) es1_glNormalPointer;
extern __typeof__(glOrthof) es1_glOrthof;
extern __typeof__(glPixelStorei) es1_glPixelStorei;
extern __typeof__(glPointParameterf) es1_glPointParameterf;
extern __typeof__(glPointParameterfv) es1_glPointParameterfv;
extern __typeof__(glPointSize) es1_glPointSize;
extern __typeof__(glPolygonOffset) es1_glPolygonOffset;
extern __typeof__(glPopMatrix) es1_glPopMatrix;
extern __typeof__(glPushMatrix) es1_glPushMatrix;
extern __typeof__(glReadPixels) es1_glReadPixels;
extern __typeof__(glRenderbufferStorageOES) es1_glRenderbufferStorageOES;
extern __typeof__(glRotatef) es1_glRotatef;
extern __typeof__(glSampleCoverage) es1_glSampleCoverage;
extern __typeof__(glScalef) es1_glScalef;
extern __typeof__(glScissor) es1_glScissor;
extern __typeof__(glShadeModel) es1_glShadeModel;
extern __typeof__(glStencilFunc) es1_glStencilFunc;
extern __typeof__(glStencilMask) es1_glStencilMask;
extern __typeof__(glStencilOp) es1_glStencilOp;
extern __typeof__(glTexCoordPointer) es1_glTexCoordPointer;
extern __typeof__(glTexEnvf) es1_glTexEnvf;
extern __typeof__(glTexEnvfv) es1_glTexEnvfv;
extern __typeof__(glTexEnviv) es1_glTexEnviv;
extern __typeof__(glTexImage2D) es1_glTexImage2D;
extern __typeof__(glTexParameterf) es1_glTexParameterf;
extern __typeof__(glTexParameterfv) es1_glTexParameterfv;
extern __typeof__(glTexParameteri) es1_glTexParameteri;
extern __typeof__(glTexParameteriv) es1_glTexParameteriv;
extern __typeof__(glTexSubImage2D) es1_glTexSubImage2D;
extern __typeof__(glTranslatef) es1_glTranslatef;
extern __typeof__(glVertexPointer) es1_glVertexPointer;
extern __typeof__(glCompressedTexImage2D) es1_glCompressedTexImage2D;
extern __typeof__(glViewport) es1_glViewport;
extern __typeof__(glGenFencesNV) es1_glGenFencesNV;
extern __typeof__(glDeleteFencesNV) es1_glDeleteFencesNV;
extern __typeof__(glSetFenceNV) es1_glSetFenceNV;
extern __typeof__(glIsFenceNV) es1_glIsFenceNV;
extern __typeof__(glTestFenceNV) es1_glTestFenceNV;
extern __typeof__(glFinishFenceNV) es1_glFinishFenceNV;

#ifndef ES1_IMPLEMENTATION
#define glActiveTexture es1_glActiveTexture
#define glAlphaFunc es1_glAlphaFunc
#define glBindFramebufferOES es1_glBindFramebufferOES
#define glBindRenderbufferOES es1_glBindRenderbufferOES
#define glBindTexture es1_glBindTexture
#define glBlendEquation es1_glBlendEquation
#define glBlendEquationSeparate es1_glBlendEquationSeparate
#define glBlendFunc es1_glBlendFunc
#define glBlendFuncSeparate es1_glBlendFuncSeparate
#define glCheckFramebufferStatusOES es1_glCheckFramebufferStatusOES
#define glClear es1_glClear
#define glClearColor es1_glClearColor
#define glClearDepthf es1_glClearDepthf
#define glClearStencil es1_glClearStencil
#define glClientActiveTexture es1_glClientActiveTexture
#define glClipPlanef es1_glClipPlanef
#define glColor4f es1_glColor4f
#define glColor4ub es1_glColor4ub
#define glColorMask es1_glColorMask
#define glColorPointer es1_glColorPointer
#define glCopyTexImage2D es1_glCopyTexImage2D
#define glCopyTexSubImage2D es1_glCopyTexSubImage2D
#define glCullFace es1_glCullFace
#define glDeleteFramebuffersOES es1_glDeleteFramebuffersOES
#define glDeleteRenderbuffersOES es1_glDeleteRenderbuffersOES
#define glDeleteTextures es1_glDeleteTextures
#define glDepthFunc es1_glDepthFunc
#define glDepthMask es1_glDepthMask
#define glDepthRangef es1_glDepthRangef
#define glDisable es1_glDisable
#define glDisableClientState es1_glDisableClientState
#define glDrawArrays es1_glDrawArrays
#define glDrawElements es1_glDrawElements
#define glEnable es1_glEnable
#define glEnableClientState es1_glEnableClientState
#define glFinish es1_glFinish
#define glFlush es1_glFlush
#define glFogf es1_glFogf
#define glFogfv es1_glFogfv
#define glFramebufferRenderbufferOES es1_glFramebufferRenderbufferOES
#define glFramebufferTexture2DOES es1_glFramebufferTexture2DOES
#define glFrontFace es1_glFrontFace
#define glFrustumf es1_glFrustumf
#define glGenerateMipmapOES es1_glGenerateMipmapOES
#define glGenFramebuffersOES es1_glGenFramebuffersOES
#define glGenRenderbuffersOES es1_glGenRenderbuffersOES
#define glGenTextures es1_glGenTextures
#define glGetBooleanv es1_glGetBooleanv
#define glGetClipPlanef es1_glGetClipPlanef
#define glGetError es1_glGetError
#define glGetFloatv es1_glGetFloatv
#define glGetFramebufferAttachmentParameterivOES es1_glGetFramebufferAttachmentParameterivOES
#define glGetIntegerv es1_glGetIntegerv
#define glGetLightfv es1_glGetLightfv
#define glGetMaterialfv es1_glGetMaterialfv
#define glGetRenderbufferParameterivOES es1_glGetRenderbufferParameterivOES
#define glGetString es1_glGetString
#define glGetTexEnvfv es1_glGetTexEnvfv
#define glGetTexEnviv es1_glGetTexEnviv
#define glGetTexParameterfv es1_glGetTexParameterfv
#define glGetTexParameteriv es1_glGetTexParameteriv
#define glHint es1_glHint
#define glIsEnabled es1_glIsEnabled
#define glIsFramebufferOES es1_glIsFramebufferOES
#define glIsRenderbufferOES es1_glIsRenderbufferOES
#define glIsTexture es1_glIsTexture
#define glLightf es1_glLightf
#define glLightfv es1_glLightfv
#define glLightModelf es1_glLightModelf
#define glLightModelfv es1_glLightModelfv
#define glLineWidth es1_glLineWidth
#define glLoadIdentity es1_glLoadIdentity
#define glLoadMatrixf es1_glLoadMatrixf
#define glLogicOp es1_glLogicOp
#define glMaterialf es1_glMaterialf
#define glMaterialfv es1_glMaterialfv
#define glMatrixMode es1_glMatrixMode
#define glMultiTexCoord4f es1_glMultiTexCoord4f
#define glMultMatrixf es1_glMultMatrixf
#define glNormal3f es1_glNormal3f
#define glNormalPointer es1_glNormalPointer
#define glOrthof es1_glOrthof
#define glPixelStorei es1_glPixelStorei
#define glPointParameterf es1_glPointParameterf
#define glPointParameterfv es1_glPointParameterfv
#define glPointSize es1_glPointSize
#define glPolygonOffset es1_glPolygonOffset
#define glPopMatrix es1_glPopMatrix
#define glPushMatrix es1_glPushMatrix
#define glReadPixels es1_glReadPixels
#define glRenderbufferStorageOES es1_glRenderbufferStorageOES
#define glRotatef es1_glRotatef
#define glSampleCoverage es1_glSampleCoverage
#define glScalef es1_glScalef
#define glScissor es1_glScissor
#define glShadeModel es1_glShadeModel
#define glStencilFunc es1_glStencilFunc
#define glStencilMask es1_glStencilMask
#define glStencilOp es1_glStencilOp
#define glTexCoordPointer es1_glTexCoordPointer
#define glTexEnvf es1_glTexEnvf
#define glTexEnvfv es1_glTexEnvfv
#define glTexEnviv es1_glTexEnviv
#define glTexImage2D es1_glTexImage2D
#define glTexParameterf es1_glTexParameterf
#define glTexParameterfv es1_glTexParameterfv
#define glTexParameteri es1_glTexParameteri
#define glTexParameteriv es1_glTexParameteriv
#define glTexSubImage2D es1_glTexSubImage2D
#define glTranslatef es1_glTranslatef
#define glVertexPointer es1_glVertexPointer
#define glCompressedTexImage2D es1_glCompressedTexImage2D
#define glViewport es1_glViewport
#define glGenFencesNV es1_glGenFencesNV
#define glDeleteFencesNV es1_glDeleteFencesNV
#define glSetFenceNV es1_glSetFenceNV
#define glIsFenceNV es1_glIsFenceNV
#define glTestFenceNV es1_glTestFenceNV
#define glFinishFenceNV es1_glFinishFenceNV

#define glAttachShader(...) es1_none()
#define glBeginQuery(...) es1_none()
#define glBindAttribLocation(...) es1_none()
#define glBindFramebuffer(...) es1_none()
#define glBindRenderbuffer(...) es1_none()
#define glBlendColor(...) es1_none()
#define glBlitFramebuffer(...) es1_none()
#define glCheckFramebufferStatus(...) es1_none()
#define glCompileShader(...) es1_none()
#define glCreateProgram(...) es1_none()
#define glCreateShader(...) es1_none()
#define glDeleteFramebuffers(...) es1_none()
#define glDeleteProgram(...) es1_none()
#define glDeleteQueries(...) es1_none()
#define glDeleteRenderbuffers(...) es1_none()
#define glDeleteShader(...) es1_none()
#define glDetachShader(...) es1_none()
#define glDisableVertexAttribArray(...) es1_none()
#define glEnableVertexAttribArray(...) es1_none()
#define glEndQuery(...) es1_none()
#define glFramebufferRenderbuffer(...) es1_none()
#define glFramebufferTexture2D(...) es1_none()
#define glGenerateMipmap(...) es1_none()
#define glGenFramebuffers(...) es1_none()
#define glGenQueries(...) es1_none()
#define glGenRenderbuffers(...) es1_none()
#define glGetActiveAttrib(...) es1_none()
#define glGetActiveUniform(...) es1_none()
#define glGetAttachedShaders(...) es1_none()
#define glGetAttribLocation(...) es1_none()
#define glGetFramebufferAttachmentParameteriv(...) es1_none()
#define glGetProgramInfoLog(...) es1_none()
#define glGetProgramiv(...) es1_none()
#define glGetQueryObjectuiv(...) es1_none()
#define glGetQueryiv(...) es1_none()
#define glGetRenderbufferParameteriv(...) es1_none()
#define glGetShaderInfoLog(...) es1_none()
#define glGetShaderSource(...) es1_none()
#define glGetShaderiv(...) es1_none()
#define glGetUniformLocation(...) es1_none()
#define glGetUniformfv(...) es1_none()
#define glGetUniformiv(...) es1_none()
#define glGetVertexAttribPointerv(...) es1_none()
#define glGetVertexAttribfv(...) es1_none()
#define glGetVertexAttribiv(...) es1_none()
#define glIsFramebuffer(...) es1_none()
#define glIsProgram(...) es1_none()
#define glIsRenderbuffer(...) es1_none()
#define glIsShader(...) es1_none()
#define glLinkProgram(...) es1_none()
#define glRenderbufferStorage(...) es1_none()
#define glShaderSource(...) es1_none()
#define glStencilFuncSeparate(...) es1_none()
#define glStencilMaskSeparate(...) es1_none()
#define glStencilOpSeparate(...) es1_none()
#define glUniform1f(...) es1_none()
#define glUniform1fv(...) es1_none()
#define glUniform1i(...) es1_none()
#define glUniform1iv(...) es1_none()
#define glUniform2f(...) es1_none()
#define glUniform2fv(...) es1_none()
#define glUniform2i(...) es1_none()
#define glUniform2iv(...) es1_none()
#define glUniform3f(...) es1_none()
#define glUniform3fv(...) es1_none()
#define glUniform3i(...) es1_none()
#define glUniform3iv(...) es1_none()
#define glUniform4f(...) es1_none()
#define glUniform4fv(...) es1_none()
#define glUniform4i(...) es1_none()
#define glUniform4iv(...) es1_none()
#define glUniformMatrix2fv(...) es1_none()
#define glUniformMatrix3fv(...) es1_none()
#define glUniformMatrix4fv(...) es1_none()
#define glUseProgram(...) es1_none()
#define glValidateProgram(...) es1_none()
#define glVertexAttrib1f(...) es1_none()
#define glVertexAttrib2f(...) es1_none()
#define glVertexAttrib3f(...) es1_none()
#define glVertexAttrib4f(...) es1_none()
#define glVertexAttrib4fv(...) es1_none()
#define glVertexAttribPointer(...) es1_none()
#endif

#endif
