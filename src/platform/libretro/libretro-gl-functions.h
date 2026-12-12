/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#ifndef LIBRETRO_GL_FUNCTIONS_H
#define LIBRETRO_GL_FUNCTIONS_H

#ifdef __ANDROID__
#include <GLES3/gl3.h>
#else
#include <GL/glcorearb.h>
#endif

/* Resolve every entry point through the frontend, including GL 1.x on Windows. */
#define LIBRETRO_GL_FUNCTIONS(X) \
	X(PFNGLACTIVETEXTUREPROC, glActiveTexture) \
	X(PFNGLATTACHSHADERPROC, glAttachShader) \
	X(PFNGLBINDBUFFERPROC, glBindBuffer) \
	X(PFNGLBINDFRAMEBUFFERPROC, glBindFramebuffer) \
	X(PFNGLBINDSAMPLERPROC, glBindSampler) \
	X(PFNGLBINDTEXTUREPROC, glBindTexture) \
	X(PFNGLBINDVERTEXARRAYPROC, glBindVertexArray) \
	X(PFNGLBLITFRAMEBUFFERPROC, glBlitFramebuffer) \
	X(PFNGLBUFFERDATAPROC, glBufferData) \
	X(PFNGLCHECKFRAMEBUFFERSTATUSPROC, glCheckFramebufferStatus) \
	X(PFNGLCLEARPROC, glClear) \
	X(PFNGLCLEARBUFFERIVPROC, glClearBufferiv) \
	X(PFNGLCLEARCOLORPROC, glClearColor) \
	X(PFNGLCLEARSTENCILPROC, glClearStencil) \
	X(PFNGLCOLORMASKPROC, glColorMask) \
	X(PFNGLCOMPILESHADERPROC, glCompileShader) \
	X(PFNGLCREATEPROGRAMPROC, glCreateProgram) \
	X(PFNGLCREATESHADERPROC, glCreateShader) \
	X(PFNGLDELETEBUFFERSPROC, glDeleteBuffers) \
	X(PFNGLDELETEFRAMEBUFFERSPROC, glDeleteFramebuffers) \
	X(PFNGLDELETEPROGRAMPROC, glDeleteProgram) \
	X(PFNGLDELETESHADERPROC, glDeleteShader) \
	X(PFNGLDELETETEXTURESPROC, glDeleteTextures) \
	X(PFNGLDELETEVERTEXARRAYSPROC, glDeleteVertexArrays) \
	X(PFNGLDEPTHFUNCPROC, glDepthFunc) \
	X(PFNGLDEPTHMASKPROC, glDepthMask) \
	X(PFNGLDISABLEPROC, glDisable) \
	X(PFNGLDRAWARRAYSPROC, glDrawArrays) \
	X(PFNGLDRAWBUFFERSPROC, glDrawBuffers) \
	X(PFNGLENABLEPROC, glEnable) \
	X(PFNGLENABLEVERTEXATTRIBARRAYPROC, glEnableVertexAttribArray) \
	X(PFNGLFINISHPROC, glFinish) \
	X(PFNGLFRAMEBUFFERTEXTURE2DPROC, glFramebufferTexture2D) \
	X(PFNGLGENBUFFERSPROC, glGenBuffers) \
	X(PFNGLGENFRAMEBUFFERSPROC, glGenFramebuffers) \
	X(PFNGLGENTEXTURESPROC, glGenTextures) \
	X(PFNGLGENVERTEXARRAYSPROC, glGenVertexArrays) \
	X(PFNGLGETATTRIBLOCATIONPROC, glGetAttribLocation) \
	X(PFNGLGETINTEGERVPROC, glGetIntegerv) \
	X(PFNGLGETPROGRAMINFOLOGPROC, glGetProgramInfoLog) \
	X(PFNGLGETPROGRAMIVPROC, glGetProgramiv) \
	X(PFNGLGETSHADERINFOLOGPROC, glGetShaderInfoLog) \
	X(PFNGLGETSTRINGPROC, glGetString) \
	X(PFNGLGETUNIFORMLOCATIONPROC, glGetUniformLocation) \
	X(PFNGLLINKPROGRAMPROC, glLinkProgram) \
	X(PFNGLPIXELSTOREIPROC, glPixelStorei) \
	X(PFNGLREADPIXELSPROC, glReadPixels) \
	X(PFNGLSCISSORPROC, glScissor) \
	X(PFNGLSHADERSOURCEPROC, glShaderSource) \
	X(PFNGLSTENCILFUNCPROC, glStencilFunc) \
	X(PFNGLSTENCILMASKPROC, glStencilMask) \
	X(PFNGLSTENCILOPPROC, glStencilOp) \
	X(PFNGLTEXIMAGE2DPROC, glTexImage2D) \
	X(PFNGLTEXPARAMETERIPROC, glTexParameteri) \
	X(PFNGLTEXSUBIMAGE2DPROC, glTexSubImage2D) \
	X(PFNGLUNIFORM1IPROC, glUniform1i) \
	X(PFNGLUNIFORM1IVPROC, glUniform1iv) \
	X(PFNGLUNIFORM2IPROC, glUniform2i) \
	X(PFNGLUNIFORM3FPROC, glUniform3f) \
	X(PFNGLUNIFORM3IPROC, glUniform3i) \
	X(PFNGLUNIFORM4IPROC, glUniform4i) \
	X(PFNGLUNIFORM4IVPROC, glUniform4iv) \
	X(PFNGLUNIFORMMATRIX2FVPROC, glUniformMatrix2fv) \
	X(PFNGLUSEPROGRAMPROC, glUseProgram) \
	X(PFNGLVERTEXATTRIBPOINTERPROC, glVertexAttribPointer) \
	X(PFNGLVIEWPORTPROC, glViewport)

struct LibretroGLFunctions {
#define LIBRETRO_GL_MEMBER(type, name) type name ## _ptr;
	LIBRETRO_GL_FUNCTIONS(LIBRETRO_GL_MEMBER)
#undef LIBRETRO_GL_MEMBER
#ifndef __ANDROID__
	PFNGLCLEARDEPTHPROC clearDepth;
#endif
	PFNGLCLEARDEPTHFPROC clearDepthf;
};

extern struct LibretroGLFunctions libretroGL;
void LibretroGLClearDepth(double depth);

#define glActiveTexture libretroGL.glActiveTexture_ptr
#define glAttachShader libretroGL.glAttachShader_ptr
#define glBindBuffer libretroGL.glBindBuffer_ptr
#define glBindFramebuffer libretroGL.glBindFramebuffer_ptr
#define glBindSampler libretroGL.glBindSampler_ptr
#define glBindTexture libretroGL.glBindTexture_ptr
#define glBindVertexArray libretroGL.glBindVertexArray_ptr
#define glBlitFramebuffer libretroGL.glBlitFramebuffer_ptr
#define glBufferData libretroGL.glBufferData_ptr
#define glCheckFramebufferStatus libretroGL.glCheckFramebufferStatus_ptr
#define glClear libretroGL.glClear_ptr
#define glClearBufferiv libretroGL.glClearBufferiv_ptr
#define glClearColor libretroGL.glClearColor_ptr
#define glClearStencil libretroGL.glClearStencil_ptr
#define glColorMask libretroGL.glColorMask_ptr
#define glCompileShader libretroGL.glCompileShader_ptr
#define glCreateProgram libretroGL.glCreateProgram_ptr
#define glCreateShader libretroGL.glCreateShader_ptr
#define glDeleteBuffers libretroGL.glDeleteBuffers_ptr
#define glDeleteFramebuffers libretroGL.glDeleteFramebuffers_ptr
#define glDeleteProgram libretroGL.glDeleteProgram_ptr
#define glDeleteShader libretroGL.glDeleteShader_ptr
#define glDeleteTextures libretroGL.glDeleteTextures_ptr
#define glDeleteVertexArrays libretroGL.glDeleteVertexArrays_ptr
#define glDepthFunc libretroGL.glDepthFunc_ptr
#define glDepthMask libretroGL.glDepthMask_ptr
#define glDisable libretroGL.glDisable_ptr
#define glDrawArrays libretroGL.glDrawArrays_ptr
#define glDrawBuffers libretroGL.glDrawBuffers_ptr
#define glEnable libretroGL.glEnable_ptr
#define glEnableVertexAttribArray libretroGL.glEnableVertexAttribArray_ptr
#define glFinish libretroGL.glFinish_ptr
#define glFramebufferTexture2D libretroGL.glFramebufferTexture2D_ptr
#define glGenBuffers libretroGL.glGenBuffers_ptr
#define glGenFramebuffers libretroGL.glGenFramebuffers_ptr
#define glGenTextures libretroGL.glGenTextures_ptr
#define glGenVertexArrays libretroGL.glGenVertexArrays_ptr
#define glGetAttribLocation libretroGL.glGetAttribLocation_ptr
#define glGetIntegerv libretroGL.glGetIntegerv_ptr
#define glGetProgramInfoLog libretroGL.glGetProgramInfoLog_ptr
#define glGetProgramiv libretroGL.glGetProgramiv_ptr
#define glGetShaderInfoLog libretroGL.glGetShaderInfoLog_ptr
#define glGetString libretroGL.glGetString_ptr
#define glGetUniformLocation libretroGL.glGetUniformLocation_ptr
#define glLinkProgram libretroGL.glLinkProgram_ptr
#define glPixelStorei libretroGL.glPixelStorei_ptr
#define glReadPixels libretroGL.glReadPixels_ptr
#define glScissor libretroGL.glScissor_ptr
#define glShaderSource libretroGL.glShaderSource_ptr
#define glStencilFunc libretroGL.glStencilFunc_ptr
#define glStencilMask libretroGL.glStencilMask_ptr
#define glStencilOp libretroGL.glStencilOp_ptr
#define glTexImage2D libretroGL.glTexImage2D_ptr
#define glTexParameteri libretroGL.glTexParameteri_ptr
#define glTexSubImage2D libretroGL.glTexSubImage2D_ptr
#define glUniform1i libretroGL.glUniform1i_ptr
#define glUniform1iv libretroGL.glUniform1iv_ptr
#define glUniform2i libretroGL.glUniform2i_ptr
#define glUniform3f libretroGL.glUniform3f_ptr
#define glUniform3i libretroGL.glUniform3i_ptr
#define glUniform4i libretroGL.glUniform4i_ptr
#define glUniform4iv libretroGL.glUniform4iv_ptr
#define glUniformMatrix2fv libretroGL.glUniformMatrix2fv_ptr
#define glUseProgram libretroGL.glUseProgram_ptr
#define glVertexAttribPointer libretroGL.glVertexAttribPointer_ptr
#define glViewport libretroGL.glViewport_ptr
#define glClearDepth LibretroGLClearDepth

#endif
